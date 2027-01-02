#pragma once
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <fcntl.h>
#include <unistd.h>
#include <ixwebsocket/IXWebSocket.h>
#include <nlohmann/json.hpp>
#include "include/base/owned_fd.h"
#include "thread-pool/include/BS_thread_pool.hpp"
#include "http_auth.h"
#include "file_channel.h"
#include "http_request.h"
#include "http_response.h"
#define UI OpenSSL_UI
#include <openssl/evp.h>
#undef UI

class RelayTunnel
{
    static constexpr std::size_t MaxBody = 16 * 1024 * 1024;
    ix::WebSocket socket;
    std::unique_ptr<Http::FileChannel> files;
    std::optional<BS::thread_pool<>> requests;
    std::function<Http::Response(const Http::Request &)> handler;
    std::atomic<uint64_t> generation{0};
    std::atomic<bool> stopping{false};
    std::string publicUrl;

    static bool ValidDeviceId(std::string_view value)
    {
        if (value.empty() || value.size() > 64 || value.front() == '-') return false;
        return value.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == std::string_view::npos;
    }

    static std::string DeviceId()
    {
        if (const char *configured = std::getenv("LS_DEVICE_ID"))
        {
            if (!ValidDeviceId(configured)) throw std::runtime_error("Invalid LS_DEVICE_ID");
            return configured;
        }
        constexpr const char *path = "./.ls_ktool_device_id";
        Io::Fd existing(open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (existing.get() >= 0)
        {
            char buffer[66]{};
            ssize_t count;
            do { count = read(existing.get(), buffer, sizeof(buffer)); } while (count < 0 && errno == EINTR);
            if (count <= 0) throw std::runtime_error("Cannot read device ID");
            std::string value(buffer, count);
            if (!value.empty() && value.back() == '\n') value.pop_back();
            if (!ValidDeviceId(value)) throw std::runtime_error("Invalid .ls_ktool_device_id");
            return value;
        }
        if (errno != ENOENT) throw std::runtime_error("Cannot open device ID");
        Http::AccessKey random;
        if (random.init() != 0) throw std::runtime_error("Cannot generate device ID");
        const std::string value = random.value().substr(0, 32);
        Io::Fd output(open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
        if (output.get() < 0) throw std::runtime_error("Cannot create device ID");
        std::size_t written = 0;
        while (written < value.size())
        {
            const ssize_t count = write(output.get(), value.data() + written, value.size() - written);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0)
            {
                unlink(path);
                throw std::runtime_error("Cannot persist device ID");
            }
            written += count;
        }
        return value;
    }

    static std::string Encode(const std::string &body)
    {
        if (body.empty()) return {};
        if (body.size() > MaxBody) throw std::runtime_error("Response too large");
        std::string encoded(4 * ((body.size() + 2) / 3) + 1, '\0');
        const int size = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(encoded.data()), reinterpret_cast<const unsigned char *>(body.data()), body.size());
        encoded.resize(size);
        return encoded;
    }

    static std::string Decode(const std::string &encoded)
    {
        if (encoded.empty()) return {};
        if (encoded.size() > 4 * ((MaxBody + 2) / 3) || encoded.size() % 4 != 0) throw std::runtime_error("Invalid request body size");
        std::string body(encoded.size() / 4 * 3, '\0');
        int size = EVP_DecodeBlock(reinterpret_cast<unsigned char *>(body.data()), reinterpret_cast<const unsigned char *>(encoded.data()), encoded.size());
        if (size < 0) throw std::runtime_error("Invalid request body");
        if (encoded.back() == '=') --size;
        if (encoded[encoded.size() - 2] == '=') --size;
        if (size < 0 || static_cast<std::size_t>(size) > MaxBody) throw std::runtime_error("Request too large");
        body.resize(size);
        return body;
    }

    void Forward(nlohmann::json envelope, uint64_t epoch)
    {
        if (stopping || generation != epoch) return;
        const std::string requestId = envelope.at("id").get<std::string>();
        nlohmann::json reply = {{"id", requestId}, {"status", 502}, {"headers", {{"content-type", "application/json"}}}, {"body", Encode(R"({"ok":false,"error":"Local HTTP request failed"})")}};
        try
        {
            const auto method = envelope.at("method").get<std::string>();
            const auto path = envelope.at("path").get<std::string>();
            if ((path != "/mcp" && path != "/api/rpc" && path != "/health") ||
                (method != "GET" && method != "POST" && method != "OPTIONS" && method != "DELETE" && method != "HEAD" && method != "PUT" && method != "PATCH"))
                throw std::runtime_error("Invalid request route");
            Http::Request request;
            request.method = method;
            request.path = path;
            request.headers = envelope.at("headers");
            if (!request.headers.is_object() || request.headers.dump().size() > 64 * 1024) throw std::runtime_error("Invalid request headers");
            for (const auto &[name, value] : request.headers.items())
                if (!value.is_string() || name.find_first_of("\r\n:") != std::string::npos || value.get_ref<const std::string &>().find_first_of("\r\n") != std::string::npos)
                    throw std::runtime_error("Invalid request header");
            request.body = Decode(envelope.at("body").get<std::string>());
            if (stopping || generation != epoch) return;
            const Http::Response response = handler(request);
            nlohmann::json headers = {{"Content-Type", "application/json; charset=utf-8"}, {"Access-Control-Allow-Origin", "*"}, {"Access-Control-Allow-Headers", "Content-Type, Authorization, MCP-Protocol-Version"}, {"Access-Control-Allow-Methods", "GET, POST, OPTIONS"}};
            for (std::size_t start = 0; start < response.extraHeaders.size();)
            {
                const auto end = response.extraHeaders.find("\r\n", start);
                const auto colon = response.extraHeaders.find(':', start);
                if (end == std::string::npos || colon >= end) throw std::runtime_error("Invalid response headers");
                const auto valueStart = response.extraHeaders.find_first_not_of(" \t", colon + 1);
                headers[response.extraHeaders.substr(start, colon - start)] = valueStart < end ? response.extraHeaders.substr(valueStart, end - valueStart) : "";
                start = end + 2;
            }
            reply = {{"id", requestId}, {"status", response.status}, {"headers", std::move(headers)}, {"body", Encode(response.body)}};
        }
        catch (const std::exception &)
        {
        }
        if (!stopping && generation == epoch) socket.send(reply.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
    }

    void OnMessage(const ix::WebSocketMessagePtr &message)
    {
        if (message->type == ix::WebSocketMessageType::Open)
        {
            ++generation;
            std::fprintf(stderr, "[HTTP] Relay connected: %s\n", publicUrl.c_str());
            return;
        }
        if (message->type == ix::WebSocketMessageType::Close || message->type == ix::WebSocketMessageType::Error)
        {
            ++generation;
            requests->purge();
            if (!stopping) std::fprintf(stderr, "[HTTP] Relay disconnected; reconnecting automatically\n");
            return;
        }
        if (message->type != ix::WebSocketMessageType::Message || stopping) return;
        try
        {
            if (message->binary || message->str.size() > 24 * 1024 * 1024) throw std::runtime_error("Invalid relay message");
            auto envelope = nlohmann::json::parse(message->str);
            const auto requestId = envelope.at("id").get<std::string>();
            if (envelope.value("type", "") != "request" || requestId.size() != 32 || requestId.find_first_not_of("0123456789abcdef") != std::string::npos)
                throw std::runtime_error("Invalid request envelope");
            if (requests->get_tasks_total() >= 32)
            {
                socket.send(nlohmann::json{{"id", requestId}, {"status", 429}, {"headers", nlohmann::json::object()}, {"body", ""}}.dump());
                return;
            }
            requests->detach_task(std::bind(&RelayTunnel::Forward, this, std::move(envelope), generation.load()));
        }
        catch (const std::exception &)
        {
            socket.close(1008, "Invalid relay request");
        }
    }

public:
    RelayTunnel() = default;
    RelayTunnel(const RelayTunnel &) = delete;
    RelayTunnel &operator=(const RelayTunnel &) = delete;
    ~RelayTunnel()
    {
        stopping = true;
        files.reset();
        socket.stop();
        if (requests)
        {
            requests->purge();
            requests->wait();
        }
    }

    int init(bool mcp, std::function<Http::Response(const Http::Request &)> dispatch, std::function<bool(std::string_view)> authorized)
    {
        if (requests) return -EALREADY;
        if (!dispatch || !authorized) return -EINVAL;
        try
        {
            const char *configured = std::getenv("LS_RELAY_URL");
            std::string base = configured ? configured : "http://114.66.36.210:9494";
            while (base.ends_with('/')) base.pop_back();
            if (!base.starts_with("http://") || base.size() <= 7 || base.find_first_of("/?#@\r\n", 7) != std::string::npos) return -EINVAL;
            const std::string deviceId = DeviceId();
            handler = std::move(dispatch);
            publicUrl = base + "/devices/" + deviceId;
            std::fprintf(stderr, "[HTTP] Device ID: %s\n[HTTP] Request URL: %s/%s\n[HTTP] Help: %s/\n", deviceId.c_str(), publicUrl.c_str(), mcp ? "mcp" : "api/rpc", base.c_str());
            requests.emplace(4);
            socket.setUrl("ws://" + base.substr(7) + "/connect/" + deviceId + "?mode=" + (mcp ? "mcp" : "rpc"));
            socket.disablePerMessageDeflate();
            socket.setPingInterval(20);
            socket.setHandshakeTimeout(10);
            socket.enableAutomaticReconnection();
            socket.setMinWaitBetweenReconnectionRetries(1000);
            socket.setMaxWaitBetweenReconnectionRetries(15000);
            socket.setOnMessageCallback(std::bind(&RelayTunnel::OnMessage, this, std::placeholders::_1));
            socket.start();
            files = std::make_unique<Http::FileChannel>();
            files->start(base, deviceId, std::move(authorized));
            return 0;
        }
        catch (const std::exception &error)
        {
            std::fprintf(stderr, "[HTTP] Relay initialization failed: %s\n", error.what());
            return -EIO;
        }
    }
};

inline std::unique_ptr<RelayTunnel> gRelayTunnel = nullptr;