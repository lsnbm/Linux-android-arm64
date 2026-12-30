#pragma once
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <semaphore>
#include <string>
#include <string_view>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "io/owned_fd.h"

class ShellExecutor
{
    using json = nlohmann::json;
    inline static std::counting_semaphore<4> slots_{4};

    static json fail(const std::string &message)
    {
        return {{"ok", false}, {"operation", "shell.execute"}, {"error", message}};
    }

    static int protectFd(Io::Fd &descriptor)
    {
        if (descriptor.get() >= 3) return 0;
        const int duplicate = fcntl(descriptor.get(), F_DUPFD_CLOEXEC, 3);
        if (duplicate < 0) return -errno;
        descriptor.reset(duplicate);
        return 0;
    }

    static int makePipe(Io::Fd &reader, Io::Fd &writer)
    {
        int descriptors[2];
        if (pipe2(descriptors, O_CLOEXEC) != 0) return -errno;
        reader.reset(descriptors[0]);
        writer.reset(descriptors[1]);
        if (const int error = protectFd(reader); error != 0) return error;
        if (const int error = protectFd(writer); error != 0) return error;
        if (fcntl(reader.get(), F_SETFL, O_NONBLOCK) < 0) return -errno;
        return 0;
    }

    struct Child
    {
        pid_t pid;

        void stop() const
        {
            if (pid <= 0) return;
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
        }

        int reap(int &status)
        {
            pid_t result;
            do
            {
                result = waitpid(pid, &status, 0);
            } while (result < 0 && errno == EINTR);
            const int error = result < 0 ? errno : 0;
            pid = -1;
            return error;
        }

        ~Child()
        {
            if (pid <= 0) return;
            stop();
            int status = 0;
            reap(status);
        }
    };

    static int drain(Io::Fd &reader, std::string &output, size_t &remaining, bool &truncated)
    {
        if (reader.get() < 0) return 0;
        char buffer[4096];
        for (size_t batch = 0; batch < 256; ++batch)
        {
            const ssize_t count = read(reader.get(), buffer, sizeof(buffer));
            if (count < 0 && errno == EINTR) continue;
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
            if (count < 0) return errno;
            if (count == 0)
            {
                reader.reset();
                return 0;
            }
            const size_t copied = std::min(static_cast<size_t>(count), remaining);
            output.append(buffer, copied);
            remaining -= copied;
            if (copied < static_cast<size_t>(count)) truncated = true;
        }
        return 0;
    }

public:
    static json Execute(const json &params)
    {
        if (!params.is_object() || !params.contains("command") || !params["command"].is_string()) return fail("command must be a string");
        const auto &command = params["command"].get_ref<const std::string &>();
        if (command.empty() || command.size() > 65536 || command.find('\0') != std::string::npos) return fail("command must contain 1..65536 bytes without NUL");
        if (params.contains("cwd") && !params["cwd"].is_string()) return fail("cwd must be a string");
        const std::string cwd = params.value("cwd", std::string{});
        if (cwd.size() > 4096 || cwd.find('\0') != std::string::npos) return fail("cwd must contain at most 4096 bytes without NUL");
        if (params.contains("timeout_ms") && (!params["timeout_ms"].is_number_integer() || params["timeout_ms"] < 1 || params["timeout_ms"] > 180000)) return fail("timeout_ms must be an integer in 1..180000");
        if (params.contains("max_output_bytes") && (!params["max_output_bytes"].is_number_integer() || params["max_output_bytes"] < 1 || params["max_output_bytes"] > 1048576)) return fail("max_output_bytes must be an integer in 1..1048576");
        if (!slots_.try_acquire()) return fail("Too many concurrent shell commands (maximum 4); retry after one completes");
        struct ReleaseSlot
        {
            ~ReleaseSlot()
            {
                slots_.release();
            }
        } releaseSlot;

        const auto started = std::chrono::steady_clock::now();
        const int timeout = params.value("timeout_ms", 30000);
        size_t remaining = params.value("max_output_bytes", size_t{65536});
        const auto deadline = started + std::chrono::milliseconds(timeout);
        Io::Fd stdoutReader, stdoutWriter, stderrReader, stderrWriter;
        if (const int error = makePipe(stdoutReader, stdoutWriter); error != 0) return fail(std::strerror(-error));
        if (const int error = makePipe(stderrReader, stderrWriter); error != 0) return fail(std::strerror(-error));
        Io::Fd input(open("/dev/null", O_RDONLY | O_CLOEXEC));
        if (input.get() < 0) return fail(std::strerror(errno));
        if (const int error = protectFd(input); error != 0) return fail(std::strerror(-error));
        const long descriptorLimit = sysconf(_SC_OPEN_MAX);
        if (descriptorLimit < 0) return fail("Cannot determine descriptor limit");
        const char *commandText = command.c_str();
        const char *directory = cwd.c_str();
        const pid_t pid = fork();
        if (pid < 0) return fail(std::strerror(errno));
        if (pid == 0)
        {
            if (dup2(stderrWriter.get(), STDERR_FILENO) < 0) _exit(126);
            if (setpgid(0, 0) != 0 || dup2(stdoutWriter.get(), STDOUT_FILENO) < 0 || dup2(input.get(), STDIN_FILENO) < 0)
            {
                constexpr char message[] = "shell: process setup failed\n";
                write(STDERR_FILENO, message, sizeof(message) - 1);
                _exit(126);
            }
            if (syscall(__NR_close_range, 3u, UINT_MAX, 0u) != 0)
                for (long descriptor = 3; descriptor < descriptorLimit; ++descriptor) close(static_cast<int>(descriptor));
            if (*directory && chdir(directory) != 0)
            {
                constexpr char message[] = "shell: cannot change working directory\n";
                write(STDERR_FILENO, message, sizeof(message) - 1);
                _exit(126);
            }
            execl("/system/bin/sh", "sh", "-c", commandText, static_cast<char *>(nullptr));
            constexpr char message[] = "shell: cannot execute /system/bin/sh\n";
            write(STDERR_FILENO, message, sizeof(message) - 1);
            _exit(127);
        }

        Child child{pid};
        setpgid(pid, pid);
        stdoutWriter.reset();
        stderrWriter.reset();
        input.reset();
        std::string stdoutText, stderrText;
        bool timedOut = false, truncated = false;
        int error = 0;
        for (;;)
        {
            siginfo_t info{};
            if (waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) != 0)
            {
                if (errno == EINTR) continue;
                error = errno;
                break;
            }
            const auto now = std::chrono::steady_clock::now();
            timedOut = info.si_pid == 0 && now >= deadline;
            const bool finished = info.si_pid != 0 || timedOut;
            if (finished) child.stop();
            error = drain(stdoutReader, stdoutText, remaining, truncated);
            if (error == 0) error = drain(stderrReader, stderrText, remaining, truncated);
            if (finished || error != 0) break;
            pollfd events[] = {{stdoutReader.get(), POLLIN, 0}, {stderrReader.get(), POLLIN, 0}};
            const int waitTime = static_cast<int>(std::clamp<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count(), 1, 20));
            if (poll(events, 2, waitTime) < 0 && errno != EINTR)
            {
                error = errno;
                break;
            }
        }
        child.stop();
        int status = 0;
        const int waitError = child.reap(status);
        if (error == 0) error = waitError;
        const int signal = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
        const int exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + signal;
        const bool ok = error == 0 && !timedOut && exitCode == 0;
        json result = {{"ok", ok}, {"operation", "shell.execute"}, {"data", {{"stdout", std::move(stdoutText)}, {"stderr", std::move(stderrText)}, {"exit_code", exitCode}, {"signal", signal}, {"timed_out", timedOut}, {"truncated", truncated}, {"duration_ms", std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count()}}}};
        if (error != 0) result["error"] = std::strerror(error);
        else if (timedOut) result["error"] = "Shell command timed out; its process group was terminated";
        else if (!ok) result["error"] = "Shell command exited with code " + std::to_string(exitCode);
        return result;
    }

    static json Dispatch(std::string_view operation, const json &params)
    {
        if (operation == "shell.execute") return Execute(params);
        if (operation == "bridge.ping") return {{"ok", true}, {"operation", operation}, {"data", {{"protocol_version", 1}, {"target_operations", false}}}};
        return {{"ok", false}, {"operation", operation}, {"error", "Only shell.execute is available in remote shell mode"}};
    }
};