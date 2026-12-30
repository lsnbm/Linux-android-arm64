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
    static json Help()
    {
        return {
            {"ok", true}, {"service", "LS_KTool"}, {"mode", 5}, {"transport", "http"}, {"endpoint", "/api/rpc"},
            {"description", "Remote shell RPC. This mode does not load or use the kernel driver."},
            {"request", {{"method", "POST"}, {"content_type", "application/json"}, {"required", {"operation"}}, {"body", {{"operation", "string"}, {"params", "object"}}}}},
            {"operations", {
                {"shell.execute", {
                    {"description", "Execute one independent command with /system/bin/sh -c."},
                    {"required", {"command"}},
                    {"params", {
                        {"command", {{"type", "string"}, {"min_length", 1}, {"max_length", 65536}, {"description", "Shell script without NUL; pipes and redirects are supported."}}},
                        {"cwd", {{"type", "string"}, {"default", ""}, {"max_length", 4096}, {"description", "Empty uses the service working directory."}}},
                        {"timeout_ms", {{"type", "integer"}, {"default", 30000}, {"minimum", 1}, {"maximum", 180000}}},
                        {"max_output_bytes", {{"type", "integer"}, {"default", 65536}, {"minimum", 1}, {"maximum", 1048576}}}
                    }},
                    {"example", {{"operation", "shell.execute"}, {"params", {{"command", "id; uname -a"}, {"cwd", "/data/local/tmp"}, {"timeout_ms", 30000}}}}}
                }},
                {"bridge.ping", {{"description", "Check connectivity."}, {"params", json::object()}, {"example", {{"operation", "bridge.ping"}}}}}
            }},
            {"file_transfer", {
                {"description", "Upload, download, or relay files with the shell.execute request templates below. For device-to-device transfers, read Base64 from the source response data.stdout and POST it to the destination. Swap endpoints for the reverse direction."},
                {"operation", "shell.execute"},
                {"encoding", "base64"},
                {"headers", {{"Content-Type", "application/json"}, {"X-Pinggy-No-Screen", "1"}}},
                {"chunk_size_bytes", 32768},
                {"max_base64_chunk_bytes", 43692},
                {"limits", {{"shell_command_bytes", 65536}, {"shell_output_bytes", 1048576}, {"http_body_bytes", 16777216}}},
                {"placeholders", {
                    {"SOURCE_FILE", "Absolute path of an existing source file; keep its contents unchanged during transfer."},
                    {"DEST_FILE", "Absolute destination path in an existing writable directory; the templates do not overwrite an existing destination."},
                    {"PART_FILE", "Unique absolute staging path beside DEST_FILE, for example DEST_FILE.TRANSFER_ID.part. Reuse it only for this transfer."},
                    {"SIZE_BYTES", "Nonnegative decimal byte count from source metadata."},
                    {"SHA256", "64 hexadecimal characters from source metadata."},
                    {"CHUNK_INDEX", "Zero-based decimal block index, from 0 to ceil(SIZE_BYTES / 32768) - 1."},
                    {"CHUNK_BYTES", "min(32768, SIZE_BYTES - CHUNK_INDEX * 32768)."},
                    {"BASE64_CHUNK", "Standard Base64 for exactly CHUNK_BYTES bytes, with no whitespace; at most 43692 characters."}
                }},
                {"workflow", json::array({
                    {{"step", "read_metadata"}, {"endpoint", "source"}, {"response", "data.stdout contains size=N on the first line and sha256sum output on the second line."},
                     {"request", {{"operation", "shell.execute"}, {"params", {{"command", R"shell(set -e; stat -c 'size=%s' 'SOURCE_FILE'; sha256sum 'SOURCE_FILE')shell"}, {"timeout_ms", 30000}, {"max_output_bytes", 65536}}}}}},
                    {{"step", "prepare_destination"}, {"endpoint", "destination"}, {"description", "Run once for a new transfer. Refuses to truncate an existing staging file."},
                     {"request", {{"operation", "shell.execute"}, {"params", {{"command", R"shell(set -e; umask 077; test ! -e 'DEST_FILE'; set -C; : > 'PART_FILE')shell"}, {"timeout_ms", 30000}, {"max_output_bytes", 65536}}}}}},
                    {{"step", "read_chunk"}, {"endpoint", "source"}, {"response", "data.stdout is Base64. Decode locally and require exactly CHUNK_BYTES bytes before forwarding."},
                     {"request", {{"operation", "shell.execute"}, {"params", {{"command", R"shell(dd if='SOURCE_FILE' bs=32768 skip=CHUNK_INDEX count=1 2>/dev/null | base64 | tr -d '\n')shell"}, {"timeout_ms", 30000}, {"max_output_bytes", 65536}}}}}},
                    {{"step", "write_chunk"}, {"endpoint", "destination"}, {"description", "Repeat read_chunk/write_chunk for each index. Repeating this write overwrites the same block without appending duplicates."},
                     {"request", {{"operation", "shell.execute"}, {"params", {{"command", R"shell(set -e; umask 077; test -f 'PART_FILE'; printf '%s' 'BASE64_CHUNK' | base64 -d > 'PART_FILE.chunk'; test "$(stat -c '%s' 'PART_FILE.chunk')" -eq CHUNK_BYTES; dd if='PART_FILE.chunk' of='PART_FILE' bs=32768 seek=CHUNK_INDEX count=1 conv=notrunc 2>/dev/null; rm 'PART_FILE.chunk')shell"}, {"timeout_ms", 30000}, {"max_output_bytes", 65536}}}}}},
                    {{"step", "verify_and_commit"}, {"endpoint", "destination"}, {"description", "After all blocks are confirmed, verify the complete file and rename it to its destination."},
                     {"request", {{"operation", "shell.execute"}, {"params", {{"command", R"shell(set -e; test "$(stat -c '%s' 'PART_FILE')" = 'SIZE_BYTES'; test "$(sha256sum 'PART_FILE' | cut -d ' ' -f1)" = 'SHA256'; test ! -e 'DEST_FILE'; mv -n 'PART_FILE' 'DEST_FILE'; test ! -e 'PART_FILE')shell"}, {"timeout_ms", 30000}, {"max_output_bytes", 65536}}}}}}
                })},
                {"rules", json::array({
                    "POST each request object to the indicated endpoint's /api/rpc. X-Pinggy-No-Screen: 1 avoids the Pinggy browser interstitial; require a JSON response.",
                    "Replace placeholders before sending. Quote paths with POSIX shell escaping, including embedded single quotes, then serialize the request with a JSON library. JSON escaping alone does not quote shell paths.",
                    "A block is 32768 raw bytes and at most 43692 Base64 characters; Base64 adds about one third to the size. Keep the entire command below 65536 bytes.",
                    "Process blocks sequentially for each PART_FILE. Never run concurrent writes or commit while a write is still running; PART_FILE.chunk is shared scratch space.",
                    "Require ok=true, data.exit_code=0, data.timed_out=false and data.truncated=false for every shell request. Set the HTTP timeout longer than timeout_ms; increase both for large-file hashing, up to 180000 ms for the shell.",
                    "Keep transfer ID, source size/hash, staging path and acknowledged block indices in client state. To resume, recheck source metadata, skip preparation and resend any unconfirmed block. Staging size alone does not prove completed blocks; without saved state, restart with a new staging path.",
                    "After a lost response, confirm the previous request has stopped before retrying. For uncertain preparation inspect the staging file; for uncertain commit inspect the destination size/hash before repeating the operation.",
                    "For an empty file run metadata, preparation and verification with no chunk requests. Leave the staging file on verification failure so the destination is never published with incomplete content.",
                    "For upload from this client, compute metadata/Base64 locally and use the destination steps. For download, use the source steps and decode/write/verify locally. A separate file-transfer RPC operation is not required."
                })}
            }},
            {"behavior", {"GET only returns help. POST executes the request and waits for the result.", "Each request is independent; cwd and environment changes do not persist.", "Commands inherit service permissions. stdin is /dev/null and no PTY is allocated.", "At most 4 commands run concurrently. Timeout or shell exit terminates the process group; detached children may survive.", "HTTP 200 does not imply success; check ok, data.exit_code, data.timed_out and data.truncated. Set the HTTP timeout longer than timeout_ms."}}
        };
    }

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