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
#include "../base/owned_fd.h"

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
            do { result = waitpid(pid, &status, 0); } while (result < 0 && errno == EINTR);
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
            if (count == 0) { reader.reset(); return 0; }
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
                {"preferred", "dedicated_channel"},
                {"preferred_scope", "public_internet"},
                {"network_usage", {
                    {"public_internet", "Use the dedicated file channel through the public relay."},
                    {"lan", "Choose any suitable transfer method, such as the Base64 Shell templates over local RPC or existing LAN tools; the public relay is not required. The device's local HTTP port does not expose /files."}
                }},
                {"dedicated_channel", {
                    {"endpoint", "/devices/<device-id>/files?path=<URL-encoded-absolute-path>"},
                    {"upload", "PUT raw application/octet-stream bytes. Add overwrite=1 to replace an existing regular file."},
                    {"download", "GET streams raw bytes with Content-Length."},
                    {"authorization", "Authorization: Bearer <device-startup-key>"},
                    {"chunk_bytes", 262144},
                    {"description", "A separate binary WebSocket transports any regular file, without Base64, Shell commands or a fixed total file-size limit. Device permissions and filesystem limits apply. Available in both MCP and RPC modes through the relay, not the local HTTP port."},
                    {"completion", "Uploads write to a temporary file beside the destination and publish only after completion. Default is no overwrite. Interrupted transfers are not automatically resumed."},
                    {"device_to_device", "Stream the sender's GET response into the receiver's PUT with the same Content-Length; use each device's own key. The relay does not store files."}
                }},
                {"description", "Use the dedicated channel for public-Internet transfers; LAN users choose their own transfer method. The Base64 Shell templates below remain a small-file fallback: encode at the sender, send through shell.execute, and decode at the receiver."},
                {"operation", "shell.execute"},
                {"encoding", "base64"},
                {"headers", {{"Content-Type", "application/json"}, {"Authorization", "Bearer <startup-key>"}}},
                {"limits", {{"shell_command_bytes", 65536}, {"default_shell_output_bytes", 65536}, {"shell_output_bytes", 1048576}, {"http_body_bytes", 16777216}, {"recommended_raw_bytes_per_request", 32768}}},
                {"placeholders", {
                    {"SOURCE_FILE", "Absolute path of the file to send. Keep it unchanged until the transfer finishes."},
                    {"DEST_FILE", "Absolute destination path in an existing writable directory. An existing file will be overwritten."},
                    {"BASE64_DATA", "The complete source response data.stdout for the file or current chunk, including any Base64 line breaks. An empty file produces an empty string."},
                    {"CHUNK_INDEX", "Zero-based block index: 0, 1, 2, ...; each block contains up to 32768 raw bytes."}
                }},
                {"workflow", json::array({
                    {{"step", "encode_source"}, {"endpoint", "source"}, {"response", "data.stdout is the Base64 text to send to the receiver."},
                     {"request", {{"operation", "shell.execute"}, {"params", {{"command", R"shell(base64 'SOURCE_FILE')shell"}, {"timeout_ms", 30000}, {"max_output_bytes", 65536}}}}}},
                    {{"step", "decode_destination"}, {"endpoint", "destination"},
                     {"request", {{"operation", "shell.execute"}, {"params", {{"command", R"shell(umask 077; printf '%s' 'BASE64_DATA' | base64 -d > 'DEST_FILE')shell"}, {"timeout_ms", 30000}, {"max_output_bytes", 65536}}}}}}
                })},
                {"chunked", {
                    {"chunk_size_bytes", 32768},
                    {"max_base64_characters", 43692},
                    {"workflow", json::array({
                        {{"step", "initialize_destination"}, {"endpoint", "destination"}, {"description", "Run once before the first block. Creates or truncates the destination file."},
                         {"request", {{"operation", "shell.execute"}, {"params", {{"command", R"shell(umask 077; : > 'DEST_FILE')shell"}, {"timeout_ms", 30000}, {"max_output_bytes", 65536}}}}}},
                        {{"step", "encode_chunk"}, {"endpoint", "source"}, {"response", "data.stdout is Base64 for this block. An empty successful response means end of file."},
                         {"request", {{"operation", "shell.execute"}, {"params", {{"command", R"shell(set -o pipefail; dd if='SOURCE_FILE' bs=32768 skip=CHUNK_INDEX count=1 2>/dev/null | base64)shell"}, {"timeout_ms", 30000}, {"max_output_bytes", 65536}}}}}},
                        {{"step", "append_chunk"}, {"endpoint", "destination"}, {"description", "Decode and append the block. Requires the file length to equal CHUNK_INDEX * 32768, so duplicate or out-of-order appends fail."},
                         {"request", {{"operation", "shell.execute"}, {"params", {{"command", R"shell(set -e; umask 077; test "$(stat -c '%s' 'DEST_FILE')" -eq $((CHUNK_INDEX * 32768)); printf '%s' 'BASE64_DATA' | base64 -d >> 'DEST_FILE')shell"}, {"timeout_ms", 30000}, {"max_output_bytes", 65536}}}}}}
                    })},
                    {"instructions", "Initialize once. Starting at CHUNK_INDEX=0, read a block, require a successful non-truncated response, decode locally to check its byte count, and append it to the receiver. Increment the index only after a successful append. Stop after a short block (<32768 bytes), or an empty successful read; never append the empty EOF block. Use these commands with Android /system/bin/sh."}
                }},
                {"rules", json::array({
                    "POST the source request to the sender's /api/rpc with its startup key. Put the complete data.stdout into BASE64_DATA and POST the destination request to the receiver's /api/rpc with the receiver's key. The relay only forwards requests.",
                    "Replace placeholders before sending. Quote paths with POSIX shell escaping, including embedded single quotes, then serialize the request with a JSON library. JSON escaping alone does not quote shell paths.",
                    "The destination command, including Base64 and the path, must fit within 65536 UTF-8 bytes. A single request holds less than 48 KiB of raw file data; the exact limit depends on command overhead, the path and Base64 line breaks. The 16 MiB HTTP body limit does not increase the shell command limit. Use 32768-byte blocks when the complete file does not fit.",
                    "Require ok=true, data.exit_code=0, data.timed_out=false and data.truncated=false on both requests. Set the HTTP timeout longer than timeout_ms.",
                    "Process blocks sequentially; do not write concurrently or blindly retry after a timeout. Confirm the previous write has stopped and inspect the destination before deciding whether to continue or restart. The length check rejects duplicate appends but cannot undo a partial write.",
                    "The receiver writes directly to DEST_FILE, overwriting it. A failed or interrupted write may leave a partial file. There is no staging file, transfer ID or atomic commit. An empty source produces an empty destination.",
                    "For upload from this client, encode locally and use decode_destination. For download to this client, use encode_source and decode data.stdout locally. No separate file-transfer RPC operation is required."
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
        if (params.contains("timeout_ms") && (!params["timeout_ms"].is_number_integer() || params["timeout_ms"] < 1 || params["timeout_ms"] > 180000))
            return fail("timeout_ms must be an integer in 1..180000");
        if (params.contains("max_output_bytes") && (!params["max_output_bytes"].is_number_integer() || params["max_output_bytes"] < 1 || params["max_output_bytes"] > 1048576))
            return fail("max_output_bytes must be an integer in 1..1048576");
        if (!slots_.try_acquire()) return fail("Too many concurrent shell commands (maximum 4); retry after one completes");
        struct ReleaseSlot
        {
            ~ReleaseSlot() { slots_.release(); }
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
            if (poll(events, 2, waitTime) < 0 && errno != EINTR) { error = errno; break; }
        }
        child.stop();
        int status = 0;
        const int waitError = child.reap(status);
        if (error == 0) error = waitError;
        const int signal = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
        const int exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + signal;
        const bool ok = error == 0 && !timedOut && exitCode == 0;
        json result = {{"ok", ok}, {"operation", "shell.execute"}, {"data", {
            {"stdout", std::move(stdoutText)}, {"stderr", std::move(stderrText)}, {"exit_code", exitCode}, {"signal", signal},
            {"timed_out", timedOut}, {"truncated", truncated},
            {"duration_ms", std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count()}}}};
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