#pragma once

#if !defined(__aarch64__)
#error "arm64_remote_call.h requires an AArch64 target."
#endif

#include <array>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

#include <asm/ptrace.h>
#include <dirent.h>
#include <elf.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ptrace.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

namespace remote_call
{

    namespace detail
    {

        enum class CallMode
        {
            HardwareBreakpoint,
            NullReturn,
        };

        struct HardwareBreakpointMode
        {
            uint64_t entryAddress;
            unsigned entryTimeoutMs = 10000;
        };

        struct ThreadCache
        {
            pid_t process = -1;
            pid_t thread = -1;
        };

        inline ThreadCache threadCache;

        inline pid_t cachedThread(pid_t process)
        {
            return threadCache.process == process ? threadCache.thread : -1;
        }

        inline void rememberThread(pid_t process, pid_t thread)
        {
            threadCache = {process, thread};
        }

        inline void forgetThread(pid_t process, pid_t thread)
        {
            if (threadCache.process == process && threadCache.thread == thread)
            {
                threadCache = {};
            }
        }

        class Arm64Session
        {
        public:
            // 通过硬件断点等待候选线程命中指定入口。
            static std::unique_ptr<Arm64Session> waitForEntry(const std::vector<pid_t> &threads, HardwareBreakpointMode mode);
            // 自动附加并暂停指定目标线程。
            static std::unique_ptr<Arm64Session> attachThread(pid_t thread, bool useNullReturn = false);

            // 恢复会话资源并在需要时解除附加。
            ~Arm64Session()
            {
                cleanup();
                if (stackDescriptor_ >= 0) ::close(stackDescriptor_);
            }
            // 禁止复制会话，避免重复释放跟踪资源。
            Arm64Session(const Arm64Session &) = delete;
            // 禁止复制赋值会话。
            Arm64Session &operator=(const Arm64Session &) = delete;

            // 使用线程原始栈调用目标函数。
            template <typename... Arguments> uint64_t call(uint64_t function, Arguments... arguments)
            {
                static_assert(sizeof...(Arguments) <= 8, "Remote call supports at most eight register arguments.");
                const std::string memoryPath = "/proc/" + std::to_string(thread_) + "/mem";
                int memoryDescriptor = open(memoryPath.c_str(), O_RDWR | O_CLOEXEC);
                if (memoryDescriptor < 0) throw std::runtime_error("Cannot open target memory for stack preservation.");
                try
                {
                    prepareStack(memoryDescriptor);
                    ::close(memoryDescriptor);
                    memoryDescriptor = -1;
                    const uint64_t result = execute(function, {registerArgument(arguments)...}, saved_.sp);
                    restoreStack();
                    return result;
                }
                catch (...)
                {
                    if (memoryDescriptor >= 0) ::close(memoryDescriptor);
                    throw;
                }
            }

            // 显式恢复寄存器、栈和断点并结束会话。
            void close()
            {
                if (!attached_) return;
                stop();
                restoreRegisters();
                restoreStack();
                if (debugSaved_) setState(NT_ARM_HW_BREAK, &debug_, debugSize_);
                trace(PTRACE_DETACH, nullptr, reinterpret_cast<void *>(static_cast<uintptr_t>(pendingSignal_)));
                attached_ = false;
            }

            // 返回本次调用使用的目标线程，供内部触发线程缓存使用。
            pid_t thread() const
            {
                return thread_;
            }

        private:
            static constexpr uint64_t kAddressMask = 0x00ffffffffffffffULL;

            struct Probe
            {
                pid_t thread = -1;
                bool attached = false;
                bool stopped = false;
                bool debugSaved = false;
                int pendingSignal = 0;
                size_t debugSize = 0;
                user_hwdebug_state originalDebug{};
            };

            // 从入口探测结果创建硬件断点会话。
            Arm64Session(const Probe &probe, HardwareBreakpointMode options) : thread_(probe.thread), mode_(CallMode::HardwareBreakpoint), entryAddress_(options.entryAddress), attached_(true), stopped_(true), debugSaved_(probe.debugSaved), returnTrapConfigured_(true), pendingSignal_(probe.pendingSignal), debugSize_(probe.debugSize), debug_(probe.originalDebug)
            {
                saveRegisters();
            }

            // 从单线程自动附加结果创建会话。
            Arm64Session(const Probe &probe) : thread_(probe.thread), mode_(CallMode::HardwareBreakpoint), entryAddress_(0), attached_(true), stopped_(true), debugSaved_(probe.debugSaved), returnTrapConfigured_(false), pendingSignal_(probe.pendingSignal), debugSize_(probe.debugSize), debug_(probe.originalDebug)
            {
                saveRegisters();
                entryAddress_ = saved_.pc;
            }

            // 等待目标线程停止并读取停止状态。
            static bool waitProbe(Probe &probe, unsigned timeoutMs)
            {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
                do
                {
                    int status = 0;
                    const pid_t result = waitpid(probe.thread, &status, __WALL | WNOHANG);
                    if (result == probe.thread)
                    {
                        if (!WIFSTOPPED(status))
                        {
                            probe.attached = false;
                            throw std::runtime_error("Hardware-breakpoint candidate thread exited.");
                        }
                        probe.stopped = true;
                        probe.pendingSignal = (static_cast<unsigned>(status) >> 16) == PTRACE_EVENT_STOP ? 0 : WSTOPSIG(status);
                        return true;
                    }
                    if (result < 0 && errno != EINTR) throw std::runtime_error("Cannot wait for hardware-breakpoint candidate.");
                    poll(nullptr, 0, 2);
                } while (timeoutMs == 0 || std::chrono::steady_clock::now() < deadline);
                return false;
            }

            // 执行一次带错误检查的候选线程 ptrace 操作。
            static void traceProbe(int request, Probe &probe, void *address = nullptr, void *data = nullptr)
            {
                if (ptrace(request, probe.thread, address, data) == -1) throw std::runtime_error("ptrace " + std::to_string(request) + " on candidate " + std::to_string(probe.thread) + ": " + std::strerror(errno));
            }

            // 保存候选线程的硬件断点寄存器。
            static bool saveProbeDebug(Probe &probe)
            {
                iovec state{&probe.originalDebug, sizeof(probe.originalDebug)};
                if (ptrace(PTRACE_GETREGSET, probe.thread, reinterpret_cast<void *>(static_cast<uintptr_t>(NT_ARM_HW_BREAK)), &state) == -1)
                {
                    if (errno == EINVAL || errno == EIO || errno == ENODEV || errno == EOPNOTSUPP) return false;
                    throw std::runtime_error("Cannot read hardware breakpoints: " + std::string(std::strerror(errno)));
                }
                probe.debugSize = state.iov_len;
                const unsigned count = probe.originalDebug.dbg_info & 255;
                if (count > 16 || probe.debugSize < 8 + count * 16) throw std::runtime_error("Invalid hardware breakpoint layout on candidate.");
                if (count == 0) return false;
                probe.debugSize = 8 + count * 16;
                probe.debugSaved = true;
                return true;
            }

            // 恢复候选线程状态并解除附加。
            static void restoreProbe(Probe &probe, uint64_t entryAddress) noexcept
            {
                if (!probe.attached) return;
                if (!probe.stopped)
                {
                    if (ptrace(PTRACE_INTERRUPT, probe.thread, nullptr, nullptr) == -1 && errno != ESRCH) std::cerr << "remote_call: cannot interrupt losing candidate " << probe.thread << '\n';
                    try
                    {
                        if (!waitProbe(probe, 2000))
                        {
                            std::cerr << "remote_call: losing candidate did not stop: " << probe.thread << '\n';
                            return;
                        }
                    }
                    catch (const std::exception &error)
                    {
                        std::cerr << "remote_call: candidate cleanup failed: " << error.what() << '\n';
                        return;
                    }
                }
                if (probe.debugSaved)
                {
                    if (probe.pendingSignal == SIGTRAP)
                    {
                        try
                        {
                            isEntryHit(probe, entryAddress);
                        }
                        catch (const std::exception &error)
                        {
                            std::cerr << "remote_call: cannot inspect candidate trap: " << error.what() << '\n';
                        }
                    }
                    iovec state{&probe.originalDebug, probe.debugSize};
                    if (ptrace(PTRACE_SETREGSET, probe.thread, reinterpret_cast<void *>(NT_ARM_HW_BREAK), &state) == -1) std::cerr << "remote_call: cannot restore candidate breakpoints: " << probe.thread << '\n';
                }
                if (ptrace(PTRACE_DETACH, probe.thread, nullptr, reinterpret_cast<void *>(static_cast<uintptr_t>(probe.pendingSignal))) == -1) std::cerr << "remote_call: cannot detach losing candidate: " << probe.thread << '\n';
                probe.attached = false;
            }

            // 判断候选线程是否命中指定入口。
            static bool isEntryHit(Probe &probe, uint64_t entryAddress)
            {
                siginfo_t information{};
                traceProbe(PTRACE_GETSIGINFO, probe, nullptr, &information);
                user_pt_regs registers{};
                iovec state{&registers, sizeof(registers)};
                traceProbe(PTRACE_GETREGSET, probe, reinterpret_cast<void *>(static_cast<uintptr_t>(NT_PRSTATUS)), &state);
                if (information.si_signo != SIGTRAP || information.si_code != TRAP_HWBKPT || registers.pc != entryAddress) return false;
                probe.pendingSignal = 0;
                return true;
            }

            // 在候选线程上安装入口硬件断点并继续运行。
            static void armProbe(Probe &probe, uint64_t entryAddress)
            {
                traceProbe(PTRACE_SEIZE, probe);
                probe.attached = true;
                traceProbe(PTRACE_INTERRUPT, probe);
                if (!waitProbe(probe, 2000)) throw std::runtime_error("Cannot stop hardware-breakpoint candidate.");

                if (!saveProbeDebug(probe)) throw std::runtime_error("Entry-triggered calls require hardware breakpoints.");
                const unsigned count = probe.originalDebug.dbg_info & 255;

                auto configured = probe.originalDebug;
                bool available = false;
                for (unsigned index = 0; index < count; ++index)
                {
                    if (configured.dbg_regs[index].ctrl & 1) continue;
                    configured.dbg_regs[index].addr = entryAddress;
                    configured.dbg_regs[index].ctrl = 0x1e5;
                    available = true;
                    break;
                }
                if (!available) throw std::runtime_error("No free hardware breakpoint slot on candidate.");
                iovec state{&configured, probe.debugSize};
                traceProbe(PTRACE_SETREGSET, probe, reinterpret_cast<void *>(static_cast<uintptr_t>(NT_ARM_HW_BREAK)), &state);
                traceProbe(PTRACE_CONT, probe, nullptr, reinterpret_cast<void *>(static_cast<uintptr_t>(probe.pendingSignal)));
                probe.pendingSignal = 0;
                probe.stopped = false;
            }

            // 设置寄存器、执行远程函数并捕获返回值。
            uint64_t execute(uint64_t function, const std::array<uint64_t, 8> &arguments, uint64_t stackPointer)
            {
                if (!attached_ || !stopped_) throw std::logic_error("Remote call requires an active, stopped session.");
                if (function == 0 || (function & 3) != 0) throw std::invalid_argument("Target function must be nonzero and four-byte aligned.");
                if (pendingSignal_ != 0) throw std::runtime_error("Target thread has an unrelated pending signal.");
                if (mode_ == CallMode::HardwareBreakpoint && !returnTrapConfigured_)
                {
                    if (!configureReturnTrap()) mode_ = CallMode::NullReturn;
                }
                if (mode_ == CallMode::HardwareBreakpoint && function == entryAddress_) throw std::invalid_argument("Target function and return breakpoint must differ.");
                auto registers = saved_;
                for (size_t index = 0; index < arguments.size(); ++index) registers.regs[index] = arguments[index];
                registers.regs[8] = 0;
                registers.regs[30] = mode_ == CallMode::HardwareBreakpoint ? entryAddress_ : 0;
                registers.pc = function;
                registers.sp = stackPointer;
                registers.pstate &= ~static_cast<uint64_t>(PSR_BTYPE_MASK);
                setState(NT_PRSTATUS, &registers, sizeof(registers));
                resume();
                wait(0);
                if (!consumeReturn())
                {
                    siginfo_t information{};
                    trace(PTRACE_GETSIGINFO, nullptr, &information);
                    user_pt_regs stopped{};
                    getState(NT_PRSTATUS, &stopped, sizeof(stopped));
                    std::ostringstream description;
                    description << "Remote function stopped: mode=" << (mode_ == CallMode::HardwareBreakpoint ? "hardware_breakpoint" : "null_return") << " signal=" << information.si_signo << " code=" << information.si_code << " pc=0x" << std::hex << stopped.pc << " function=0x" << function << " fault=0x" << reinterpret_cast<uintptr_t>(information.si_addr);
                    throw std::runtime_error(description.str());
                }
                user_pt_regs result{};
                getState(NT_PRSTATUS, &result, sizeof(result));
                if (result.sp != registers.sp) throw std::runtime_error("Remote function returned with an unexpected stack pointer.");
                restoreRegisters();
                return result.regs[0];
            }

            // 确认会话线程当前处于暂停状态。
            void ensureStopped()
            {
                if (!attached_ || !stopped_) throw std::logic_error("Stack access requires an active, stopped session.");
                user_pt_regs registers{};
                if (getState(NT_PRSTATUS, &registers, sizeof(registers)) != sizeof(registers)) throw std::runtime_error("Cannot confirm stopped thread state.");
            }

            // 备份调用可能覆盖的目标栈区域。
            void prepareStack(int memoryDescriptor)
            {
                ensureStopped();
                if (stackDescriptor_ >= 0) throw std::logic_error("Call stack is already backed up.");
                constexpr size_t reserveSize = 128 * 1024;
                const uint64_t stack = saved_.sp & kAddressMask;
                if ((stack & 15) != 0 || stack < reserveSize) throw std::runtime_error("Invalid saved ARM64 stack pointer.");
                const uint64_t begin = stack - reserveSize;
                if (!writableStackRange(begin, stack)) throw std::runtime_error("Insufficient readable and writable stack space.");
                const int flags = fcntl(memoryDescriptor, F_GETFL);
                if (flags < 0 || (flags & O_ACCMODE) != O_RDWR) throw std::invalid_argument("Stack preservation requires an O_RDWR target-memory descriptor.");
                const int descriptor = fcntl(memoryDescriptor, F_DUPFD_CLOEXEC, 0);
                if (descriptor < 0) throw std::runtime_error("Cannot duplicate target-memory descriptor.");
                std::vector<uint8_t> original;
                try
                {
                    original.resize(reserveSize);
                    transferMemory(descriptor, begin, original.data(), original.size(), false);
                }
                catch (...)
                {
                    ::close(descriptor);
                    throw;
                }
                stackDescriptor_ = descriptor;
                stackBackup_ = std::move(original);
                stackBackupAddress_ = begin;
            }

            // 为无入口调用安装返回硬件断点。
            bool configureReturnTrap()
            {
                if (!debugSaved_) return false;
                auto configured = debug_;
                const unsigned count = debug_.dbg_info & 255;
                for (unsigned index = 0; index < count; ++index)
                {
                    if (configured.dbg_regs[index].ctrl & 1) continue;
                    configured.dbg_regs[index].addr = entryAddress_;
                    configured.dbg_regs[index].ctrl = 0x1e5;
                    iovec state{&configured, debugSize_};
                    if (ptrace(PTRACE_SETREGSET, thread_, reinterpret_cast<void *>(static_cast<uintptr_t>(NT_ARM_HW_BREAK)), &state) == -1)
                    {
                        const int failure = errno;
                        setState(NT_ARM_HW_BREAK, &debug_, debugSize_);
                        if (failure == ENOSPC || failure == ENODEV || failure == EOPNOTSUPP) return false;
                        throw std::runtime_error("Cannot install return breakpoint: " + std::string(std::strerror(failure)));
                    }
                    returnTrapConfigured_ = true;
                    return true;
                }
                return false;
            }

            // 检查目标栈范围是否可读写。
            bool writableStackRange(uint64_t begin, uint64_t end) const
            {
                std::ifstream input("/proc/" + std::to_string(thread_) + "/maps");
                std::string line;
                while (std::getline(input, line))
                {
                    std::istringstream fields(line);
                    std::string range;
                    std::string permissions;
                    if (!(fields >> range >> permissions)) continue;
                    const auto separator = range.find('-');
                    if (separator == std::string::npos) continue;
                    const uint64_t mappedBegin = std::stoull(range.substr(0, separator), nullptr, 16);
                    const uint64_t mappedEnd = std::stoull(range.substr(separator + 1), nullptr, 16);
                    if (begin >= mappedBegin && end <= mappedEnd) return permissions.size() >= 2 && permissions[0] == 'r' && permissions[1] == 'w';
                }
                return false;
            }

            // 在目标进程内存描述符上完成完整读写。
            static void transferMemory(int descriptor, uint64_t address, void *buffer, size_t size, bool writing)
            {
                size_t completed = 0;
                while (completed < size)
                {
                    auto *bytes = static_cast<uint8_t *>(buffer) + completed;
                    const off_t offset = static_cast<off_t>(address + completed);
                    const ssize_t count = writing ? pwrite(descriptor, bytes, size - completed, offset) : pread(descriptor, bytes, size - completed, offset);
                    if (count < 0 && errno == EINTR) continue;
                    if (count <= 0) throw std::runtime_error(writing ? "Call stack backup write failed." : "Call stack backup read failed.");
                    completed += static_cast<size_t>(count);
                }
            }

            // 恢复临时栈备份并关闭复制的内存描述符。
            void restoreStack()
            {
                if (stackDescriptor_ < 0) return;
                ensureStopped();
                transferMemory(stackDescriptor_, stackBackupAddress_, stackBackup_.data(), stackBackup_.size(), true);
                ::close(stackDescriptor_);
                stackDescriptor_ = -1;
                stackBackup_.clear();
                stackBackupAddress_ = 0;
            }

            // 将一个调用参数转换为 ARM64 通用寄存器值。
            template <typename Value> static uint64_t registerArgument(Value value)
            {
                static_assert(std::is_integral_v<Value> || std::is_enum_v<Value> || std::is_pointer_v<Value> || std::is_null_pointer_v<Value>, "Only integer, enum and pointer register arguments are supported; floats and aggregates require a different ABI.");
                static_assert(sizeof(Value) <= sizeof(uint64_t), "Argument does not fit an ARM64 register.");
                if constexpr (std::is_null_pointer_v<Value>) return 0;
                else if constexpr (std::is_pointer_v<Value>) return reinterpret_cast<uint64_t>(value);
                else return static_cast<uint64_t>(value);
            }

            // 保存通用、FP/SIMD 和可用的 SVE 寄存器。
            void saveRegisters()
            {
                if (getState(NT_PRSTATUS, &saved_, sizeof(saved_)) != sizeof(saved_)) throw std::runtime_error("Unexpected ARM64 register layout.");
                if ((saved_.sp & 15) != 0) throw std::runtime_error("Unaligned ARM64 stack pointer.");
                if (getState(NT_PRFPREG, &floatingPoint_, sizeof(floatingPoint_)) != sizeof(floatingPoint_)) throw std::runtime_error("Unexpected FP register layout.");
                user_sve_header header{};
                iovec buffer{&header, sizeof(header)};
                if (ptrace(PTRACE_GETREGSET, thread_, reinterpret_cast<void *>(NT_ARM_SVE), &buffer) == 0)
                {
                    if (header.size < sizeof(header) || header.size > 1024 * 1024) throw std::runtime_error("Invalid SVE state size.");
                    sve_.resize(header.size);
                    if (getState(NT_ARM_SVE, sve_.data(), sve_.size()) != sve_.size()) throw std::runtime_error("Incomplete SVE snapshot.");
                }
                else if (errno != EINVAL && errno != EIO && errno != ENODEV)
                {
                    throw std::runtime_error("Cannot capture SVE state.");
                }
                registersSaved_ = true;
            }

            // 执行当前线程的 ptrace 操作并检查错误。
            void trace(int request, void *address = nullptr, void *data = nullptr)
            {
                if (ptrace(request, thread_, address, data) == -1)
                {
                    throw std::runtime_error("ptrace " + std::to_string(request) + ": " + std::strerror(errno));
                }
            }

            // 读取目标寄存器集合。
            size_t getState(int kind, void *data, size_t size)
            {
                iovec buffer{data, size};
                trace(PTRACE_GETREGSET, reinterpret_cast<void *>(static_cast<uintptr_t>(kind)), &buffer);
                return buffer.iov_len;
            }

            // 写入目标寄存器集合。
            void setState(int kind, const void *data, size_t size)
            {
                iovec buffer{const_cast<void *>(data), size};
                trace(PTRACE_SETREGSET, reinterpret_cast<void *>(static_cast<uintptr_t>(kind)), &buffer);
            }

            // 等待当前线程停止或返回。
            bool wait(unsigned milliseconds)
            {
                auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
                do
                {
                    int status = 0;
                    pid_t result = waitpid(thread_, &status, __WALL | WNOHANG);
                    if (result == thread_)
                    {
                        if (!WIFSTOPPED(status))
                        {
                            attached_ = false;
                            throw std::runtime_error("Target thread exited.");
                        }
                        stopped_ = true;
                        pendingSignal_ = (static_cast<unsigned>(status) >> 16) == PTRACE_EVENT_STOP ? 0 : WSTOPSIG(status);
                        return true;
                    }
                    if (result < 0 && errno != EINTR) throw std::runtime_error("Cannot wait for target thread.");
                    poll(nullptr, 0, 2);
                } while (milliseconds == 0 || std::chrono::steady_clock::now() < deadline);
                return false;
            }

            // 暂停当前会话线程。
            void stop()
            {
                if (stopped_) return;
                trace(PTRACE_INTERRUPT);
                if (!wait(2000)) throw std::runtime_error("Target thread did not stop.");
            }

            // 继续当前会话线程执行。
            void resume()
            {
                trace(PTRACE_CONT, nullptr, reinterpret_cast<void *>(static_cast<uintptr_t>(pendingSignal_)));
                pendingSignal_ = 0;
                stopped_ = false;
            }

            // 消费预期的硬件断点返回。
            bool consumeHardwareBreakpoint()
            {
                siginfo_t information{};
                trace(PTRACE_GETSIGINFO, nullptr, &information);
                user_pt_regs registers{};
                getState(NT_PRSTATUS, &registers, sizeof(registers));
                if (information.si_signo != SIGTRAP || information.si_code != TRAP_HWBKPT || registers.pc != entryAddress_) return false;
                pendingSignal_ = 0;
                return true;
            }

            // 消费预期的零地址异常返回。
            bool consumeNullReturn()
            {
                siginfo_t information{};
                trace(PTRACE_GETSIGINFO, nullptr, &information);
                user_pt_regs registers{};
                getState(NT_PRSTATUS, &registers, sizeof(registers));
                if (information.si_signo != SIGSEGV || information.si_code != SEGV_MAPERR || registers.pc != 0 || information.si_addr != nullptr) return false;
                pendingSignal_ = 0;
                return true;
            }

            // 按当前模式消费远程调用返回事件。
            bool consumeReturn()
            {
                switch (mode_)
                {
                case CallMode::HardwareBreakpoint:
                    return consumeHardwareBreakpoint();
                case CallMode::NullReturn:
                    return consumeNullReturn();
                }
                throw std::logic_error("Unknown remote-call mode.");
            }

            // 恢复调用前的寄存器状态。
            void restoreRegisters()
            {
                if (!registersSaved_) return;
                setState(NT_PRFPREG, &floatingPoint_, sizeof(floatingPoint_));
                if (!sve_.empty()) setState(NT_ARM_SVE, sve_.data(), sve_.size());
                setState(NT_PRSTATUS, &saved_, sizeof(saved_));
            }

            // 析构路径的非抛出清理。
            void cleanup() noexcept
            {
                if (!attached_) return;
                try
                {
                    close();
                }
                catch (const std::exception &error)
                {
                    std::cerr << "trace_cleanup_error: " << error.what() << '\n';
                    ptrace(PTRACE_DETACH, thread_, nullptr, reinterpret_cast<void *>(static_cast<uintptr_t>(pendingSignal_)));
                }
            }

            pid_t thread_;
            CallMode mode_;
            uint64_t entryAddress_;
            bool attached_ = false;
            bool stopped_ = false;
            bool debugSaved_ = false;
            bool registersSaved_ = false;
            bool returnTrapConfigured_ = false;
            int pendingSignal_ = 0;
            size_t debugSize_ = 0;
            user_hwdebug_state debug_{};
            user_pt_regs saved_{};
            user_fpsimd_state floatingPoint_{};
            std::vector<unsigned char> sve_;
            int stackDescriptor_ = -1;
            uint64_t stackBackupAddress_ = 0;
            std::vector<uint8_t> stackBackup_;
        };

        // 自动附加并暂停指定目标线程。
        inline std::unique_ptr<Arm64Session> Arm64Session::attachThread(pid_t thread, bool useNullReturn)
        {
            if (thread <= 0) throw std::invalid_argument("Invalid target thread.");
            Probe probe{};
            probe.thread = thread;
            if (ptrace(PTRACE_SEIZE, thread, nullptr, nullptr) == 0)
            {
                probe.attached = true;
            }
            else
            {
                throw std::runtime_error("Cannot attach target thread: " + std::string(std::strerror(errno)));
            }
            try
            {
                traceProbe(PTRACE_INTERRUPT, probe);
                if (!waitProbe(probe, 2000)) throw std::runtime_error("Cannot stop target thread.");
                saveProbeDebug(probe);
                std::unique_ptr<Arm64Session> session(new Arm64Session(probe));
                if (useNullReturn) session->mode_ = CallMode::NullReturn;
                probe.attached = false;
                return session;
            }
            catch (...)
            {
                restoreProbe(probe, 0);
                throw;
            }
        }

        // 并行等待候选线程执行到指定安全入口。
        inline std::unique_ptr<Arm64Session> Arm64Session::waitForEntry(const std::vector<pid_t> &threads, HardwareBreakpointMode mode)
        {
            if (mode.entryAddress == 0 || (mode.entryAddress & 3) != 0) throw std::invalid_argument("Hardware-breakpoint entry must be a nonzero, four-byte-aligned address.");
            if (mode.entryTimeoutMs == 0) throw std::invalid_argument("Hardware-breakpoint entry timeout must be nonzero.");

            std::vector<Probe> probes;
            probes.reserve(threads.size());
            std::vector<pid_t> ordered = threads;
            std::sort(ordered.begin(), ordered.end());
            ordered.erase(std::unique(ordered.begin(), ordered.end()), ordered.end());
            for (pid_t thread : ordered)
            {
                if (thread > 0)
                {
                    Probe probe{};
                    probe.thread = thread;
                    probes.push_back(probe);
                }
            }
            if (probes.empty()) throw std::invalid_argument("No valid hardware-breakpoint candidate threads.");

            const auto cleanup = [&]() noexcept
            {
                for (auto probe = probes.rbegin(); probe != probes.rend(); ++probe) restoreProbe(*probe, mode.entryAddress);
            };
            size_t armedProbes = 0;
            try
            {
                for (Probe &probe : probes)
                {
                    try
                    {
                        armProbe(probe, mode.entryAddress);
                        ++armedProbes;
                    }
                    catch (const std::exception &)
                    {
                        restoreProbe(probe, mode.entryAddress);
                    }
                }
                if (armedProbes == 0) throw std::runtime_error("No usable hardware-breakpoint candidate threads.");
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(mode.entryTimeoutMs);
                while (std::chrono::steady_clock::now() < deadline)
                {
                    for (Probe &probe : probes)
                    {
                        if (!probe.attached || probe.stopped || !waitProbe(probe, 1)) continue;
                        if (!isEntryHit(probe, mode.entryAddress))
                        {
                            // 非入口信号只淘汰当前线程，不影响其他候选线程。
                            restoreProbe(probe, mode.entryAddress);
                            continue;
                        }

                        std::unique_ptr<Arm64Session> selected(new Arm64Session(probe, mode));
                        probe.attached = false;
                        for (Probe &other : probes)
                        {
                            if (&other != &probe) restoreProbe(other, mode.entryAddress);
                        }
                        return selected;
                    }
                }
                cleanup();
                throw std::runtime_error("The target thread did not reach the requested entry point.");
            }
            catch (...)
            {
                cleanup();
                throw;
            }
        }

        // 按线程名称筛选候选并等待指定入口。
        template <typename ThreadFilter> std::unique_ptr<Arm64Session> findThread(pid_t process, HardwareBreakpointMode mode, ThreadFilter filter)
        {
            const std::string root = "/proc/" + std::to_string(process) + "/task";
            std::unique_ptr<DIR, int (*)(DIR *)> directory(opendir(root.c_str()), closedir);
            if (!directory) throw std::runtime_error("Cannot enumerate target threads.");
            std::vector<pid_t> candidates;
            while (dirent *entry = readdir(directory.get()))
            {
                char *tail = nullptr;
                const long value = std::strtol(entry->d_name, &tail, 10);
                if (tail == entry->d_name || *tail != '\0' || value <= 0 || value > std::numeric_limits<pid_t>::max()) continue;
                std::ifstream input(root + "/" + entry->d_name + "/comm");
                std::string name;
                if (std::getline(input, name) && filter(name)) candidates.push_back(static_cast<pid_t>(value));
            }
            return Arm64Session::waitForEntry(candidates, mode);
        }
        // 在进程线程中选择第一条可用线程。
        inline std::unique_ptr<detail::Arm64Session> attachAnyThread(pid_t process)
        {
            const std::string root = "/proc/" + std::to_string(process) + "/task";
            std::unique_ptr<DIR, int (*)(DIR *)> directory(opendir(root.c_str()), closedir);
            if (!directory) throw std::runtime_error("Cannot enumerate target threads.");
            std::vector<pid_t> candidates;
            while (dirent *entry = readdir(directory.get()))
            {
                char *tail = nullptr;
                const long value = std::strtol(entry->d_name, &tail, 10);
                if (tail == entry->d_name || *tail != '\0' || value <= 0 || value > std::numeric_limits<pid_t>::max()) continue;
                candidates.push_back(static_cast<pid_t>(value));
            }
            std::sort(candidates.begin(), candidates.end());
            auto mainThread = std::find(candidates.begin(), candidates.end(), process);
            if (mainThread != candidates.end()) std::rotate(candidates.begin(), mainThread, mainThread + 1);
            std::string lastError = "No usable target threads.";
            for (pid_t thread : candidates)
            {
                try
                {
                    return detail::Arm64Session::attachThread(thread);
                }
                catch (const std::exception &error)
                {
                    lastError = error.what();
                }
            }
            throw std::runtime_error(lastError);
        }
    } // namespace detail

    // 自动选择线程并调用目标函数，trigger 为零时不等待安全入口。
    template <typename... Arguments> uint64_t call(uint32_t tgid, uint64_t function, uint64_t trigger, Arguments... arguments)
    {
        if (tgid == 0 || tgid > static_cast<uint32_t>(std::numeric_limits<pid_t>::max()) || tgid == static_cast<uint32_t>(getpid())) throw std::invalid_argument("Invalid remote process ID.");
        if (function == 0 || (function & 3) != 0 || (trigger & 3) != 0 || function == trigger) throw std::invalid_argument("Invalid target function or trigger address.");
        const pid_t process = static_cast<pid_t>(tgid);
        std::ifstream status("/proc/" + std::to_string(process) + "/status");
        std::string line;
        pid_t actualTgid = -1;
        while (std::getline(status, line))
        {
            if (line.rfind("Tgid:", 0) == 0) actualTgid = static_cast<pid_t>(std::strtol(line.c_str() + 5, nullptr, 10));
        }
        if (actualTgid != process) throw std::invalid_argument("call expects a live process TGID, not a worker TID.");
        std::unique_ptr<detail::Arm64Session> session;
        const pid_t cached = detail::cachedThread(process);
        if (cached > 0)
        {
            try
            {
                session = trigger != 0 ? detail::Arm64Session::waitForEntry(std::vector<pid_t>{cached}, detail::HardwareBreakpointMode{trigger, 500}) : detail::Arm64Session::attachThread(cached);
            }
            catch (const std::exception &)
            {
                detail::forgetThread(process, cached);
            }
        }
        if (!session)
        {
            try
            {
                session = trigger != 0 ? detail::Arm64Session::waitForEntry(std::vector<pid_t>{process}, detail::HardwareBreakpointMode{trigger, 500}) : detail::Arm64Session::attachThread(process);
            }
            catch (const std::exception &)
            {
            }
        }
        if (!session)
        {
            session = trigger != 0 ? detail::findThread(process, detail::HardwareBreakpointMode{trigger}, [](const std::string &) { return true; }) : detail::attachAnyThread(process);
        }
        detail::rememberThread(process, session->thread());
        const uint64_t result = session->call(function, arguments...);
        session->close();
        return result;
    }

} // namespace remote_call