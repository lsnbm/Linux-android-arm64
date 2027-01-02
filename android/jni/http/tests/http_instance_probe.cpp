#include <arpa/inet.h>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <sys/socket.h>
#include "application/http_instance.h"

int main(int argc, char **argv)
{
    const std::string_view mode = argc > 1 ? argv[1] : "";
    unsigned port = 0;
    if (mode == "--replace")
    {
        if (argc != 3) return 2;
        const auto parsed = std::from_chars(argv[2], argv[2] + std::strlen(argv[2]), port);
        if (parsed.ec != std::errc{} || *parsed.ptr != '\0' || port == 0 || port > 65535) return 2;
    }
    else if (!mode.empty() && mode != "--listen" && mode != "--legacy") return 2;
    HttpInstance instance;
    int status = mode == "--legacy" ? 0 : instance.acquire("./.ls_ktool_http_9494.lock");
    if (status == 0 && mode == "--replace") status = instance.stopLegacyListener(static_cast<uint16_t>(port));
    if (status != 0)
    {
        std::fprintf(stderr, "HTTP instance probe failed: %d\n", status);
        return 1;
    }
    Io::Fd listener;
    if (!mode.empty())
    {
        listener.reset(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
        if (listener.get() < 0) return 1;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(static_cast<uint16_t>(port));
        if (bind(listener.get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 || listen(listener.get(), 1) != 0) return 1;
        socklen_t length = sizeof(address);
        if (getsockname(listener.get(), reinterpret_cast<sockaddr *>(&address), &length) != 0) return 1;
        std::printf("HTTP_INSTANCE_LISTENING %u\n", ntohs(address.sin_port));
    }
    else std::puts("HTTP_INSTANCE_LOCK_READY");
    std::fflush(stdout);
    return std::getchar() == EOF ? 0 : 1;
}