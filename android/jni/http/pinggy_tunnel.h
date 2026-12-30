#pragma once
#include <cerrno>
#include <cstdint>
#include <format>
#include <memory>
#include <print>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <pinggy.h>

class PinggyTunnel
{
    std::jthread worker;

    static void Established(void *, pinggy_ref_t, pinggy_len_t count, pinggy_char_p_p_t urls)
    {
        for (pinggy_len_t index = 0; index < count; ++index)
            if (urls[index]) std::println(stderr, "[HTTP] Pinggy public URL: {}", urls[index]);
    }

    static void Failed(void *, pinggy_ref_t, pinggy_const_char_p_t message)
    {
        std::println(stderr, "[HTTP] Pinggy connection failed: {}", message ? message : "unknown");
    }

    static void Run(std::stop_token stop, std::uint16_t port)
    {
        struct Reference
        {
            pinggy_ref_t value = 0;
            ~Reference() { if (value) pinggy_free_ref(value); }
        } config, tunnel;
        try
        {
            char logPath[] = "/proc/self/fd/2";
            pinggy_set_log_path(logPath);
            config.value = pinggy_create_config();
            if (!config.value) throw std::runtime_error("cannot create SDK configuration");
            char server[] = "a.pinggy.io:443";
            char serverName[] = "a.pinggy.io";
            std::string forwarding = std::format("http://127.0.0.1:{}", port);
            pinggy_config_set_server_address(config.value, server);
            pinggy_config_set_sni_server_name(config.value, serverName);
            pinggy_config_set_ssl(config.value, pinggy_true);
            pinggy_config_set_insecure(config.value, pinggy_false);
            pinggy_config_set_connect_timeout_ms(config.value, 15000);
            pinggy_config_set_establish_timeout_ms(config.value, 15000);
            pinggy_config_add_forwarding_simple(config.value, forwarding.data());
            pinggy_config_set_https_only(config.value, pinggy_true);
            tunnel.value = pinggy_tunnel_initiate(config.value);
            if (!tunnel.value) throw std::runtime_error("cannot create SDK tunnel");
            pinggy_tunnel_set_on_tunnel_established_callback(tunnel.value, Established, nullptr);
            pinggy_tunnel_set_on_tunnel_failed_callback(tunnel.value, Failed, nullptr);
            bool running = !stop.stop_requested() && pinggy_tunnel_start_non_blocking(tunnel.value);
            while (running && !stop.stop_requested()) running = pinggy_tunnel_resume_timeout(tunnel.value, 200);
            pinggy_tunnel_stop(tunnel.value);
            if (!stop.stop_requested()) std::println(stderr, "[HTTP] Pinggy disconnected; local HTTP remains available. Restart this mode to reconnect.");
        }
        catch (const std::exception &error)
        {
            if (tunnel.value) pinggy_tunnel_stop(tunnel.value);
            std::println(stderr, "[HTTP] Pinggy SDK failed: {}", error.what());
        }
    }

public:
    PinggyTunnel() = default;
    PinggyTunnel(const PinggyTunnel &) = delete;
    PinggyTunnel &operator=(const PinggyTunnel &) = delete;
    ~PinggyTunnel()
    {
        worker.request_stop();
        if (worker.joinable()) worker.join();
    }

    int init(std::uint16_t port)
    {
        if (worker.joinable()) return -EALREADY;
        if (port == 0) return -EINVAL;
        try
        {
            std::println(stderr, "[HTTP] Pinggy SDK starting; public requests do not require a token");
            worker = std::jthread(Run, port);
            return 0;
        }
        catch (const std::bad_alloc &) { return -ENOMEM; }
        catch (const std::system_error &error) { return -error.code().value(); }
        catch (...) { return -EIO; }
    }
};

inline std::unique_ptr<PinggyTunnel> gPinggyTunnel = nullptr;