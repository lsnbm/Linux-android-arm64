#pragma once
#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <ixwebsocket/IXWebSocket.h>
#include <nlohmann/json.hpp>
#include "thread-pool/include/BS_thread_pool.hpp"
#include "file_stream.h"

namespace Http
{
    class FileChannel
    {
        struct Transfer
        {
            FileStream stream;
            std::atomic<bool> busy{false};
            std::chrono::steady_clock::time_point touched = std::chrono::steady_clock::now();
        };

        ix::WebSocket socket;
        std::optional<BS::thread_pool<>> workers;
        std::function<bool(std::string_view)> authorized;
        std::mutex mutex;
        std::unordered_map<std::string, std::shared_ptr<Transfer>> transfers;
        std::atomic<uint64_t> generation{0};
        std::atomic<bool> stopping{false};

        static int HttpStatus(int error)
        {
            switch (-error)
            {
            case EACCES: case EPERM: return 403;
            case ENOENT: case ENOTDIR: return 404;
            case EEXIST: return 409;
            case ENOSPC: case EDQUOT: return 507;
            case EFBIG: return 413;
            case EINVAL: case ENAMETOOLONG: case ELOOP: return 400;
            default: return 500;
            }
        }

        void Clear()
        {
            std::scoped_lock lock(mutex);
            transfers.clear();
        }

        void Process(std::string id, nlohmann::json command, std::string block, bool binary, uint64_t epoch)
        {
            if (stopping || generation != epoch) return;
            std::shared_ptr<Transfer> transfer;
            bool acquired = false, release = false, rawResponse = false;
            std::string output;
            nlohmann::json reply = {{"id", id}, {"status", 200}};
            try
            {
                const std::string operation = binary ? "write" : command.at("op").get<std::string>();
                if (operation == "open")
                {
                    if (!authorized(command.value("authorization", std::string{})))
                    {
                        reply["status"] = 401;
                        reply["error"] = "A valid device startup Bearer key is required";
                    }
                    else
                    {
                        {
                            std::scoped_lock lock(mutex);
                            if (stopping || generation != epoch) return;
                            if (transfers.contains(id) || transfers.size() >= 2)
                            {
                                reply["status"] = 429;
                                reply["error"] = "At most two concurrent file transfers are allowed";
                            }
                            else
                            {
                                transfer = std::make_shared<Transfer>();
                                transfer->busy = true;
                                acquired = true;
                                transfers.emplace(id, transfer);
                            }
                        }
                        if (transfer)
                        {
                            const auto method = command.at("method").get<std::string>();
                            if (method != "GET" && method != "PUT") throw std::runtime_error("Invalid file method");
                            const bool known = command.contains("size") && !command["size"].is_null();
                            if (known && !command["size"].is_number_unsigned()) throw std::runtime_error("Invalid file size");
                            const int status = transfer->stream.open(command.at("path").get<std::string>(), method == "PUT", id,
                                command.value("overwrite", false), known, known ? command["size"].get<uint64_t>() : 0);
                            if (status != 0)
                            {
                                release = true;
                                reply["status"] = HttpStatus(status);
                                reply["error"] = "Cannot open requested regular file";
                            }
                            else reply["size"] = transfer->stream.size();
                        }
                    }
                }
                else
                {
                    {
                        std::scoped_lock lock(mutex);
                        auto found = transfers.find(id);
                        if (found != transfers.end()) transfer = found->second;
                    }
                    if (!transfer)
                    {
                        if (operation == "cancel") return;
                        throw std::runtime_error("Unknown file transfer");
                    }
                    if (transfer->busy.exchange(true)) throw std::runtime_error("File transfer already has a pending operation");
                    acquired = true;
                    int status = 0;
                    if (operation == "write")
                    {
                        status = transfer->stream.write(block);
                        reply["bytes"] = transfer->stream.bytes();
                    }
                    else if (operation == "read")
                    {
                        status = transfer->stream.read(output);
                        rawResponse = status == 0;
                    }
                    else if (operation == "finish")
                    {
                        status = transfer->stream.finish();
                        release = true;
                        reply["status"] = 201;
                    }
                    else if (operation == "cancel") release = true;
                    else throw std::runtime_error("Unknown file operation");
                    if (status != 0)
                    {
                        release = true;
                        reply["status"] = HttpStatus(status);
                        reply["error"] = "File operation failed";
                    }
                }
            }
            catch (const std::exception &)
            {
                release = acquired;
                reply["status"] = 400;
                reply["error"] = "Invalid file request";
            }
            if (transfer && acquired)
            {
                std::scoped_lock lock(mutex);
                transfer->touched = std::chrono::steady_clock::now();
                transfer->busy = false;
                if (release)
                {
                    auto found = transfers.find(id);
                    if (found != transfers.end() && found->second == transfer) transfers.erase(found);
                }
            }
            if (!stopping && generation == epoch)
            {
                if (rawResponse) socket.sendBinary(id + output);
                else socket.send(reply.dump());
            }
        }

        void OnMessage(const ix::WebSocketMessagePtr &message)
        {
            if (message->type == ix::WebSocketMessageType::Open)
            {
                ++generation;
                std::fprintf(stderr, "[HTTP] File transfer channel connected\n");
                return;
            }
            if (message->type == ix::WebSocketMessageType::Close || message->type == ix::WebSocketMessageType::Error)
            {
                ++generation;
                workers->purge();
                Clear();
                if (!stopping) std::fprintf(stderr, "[HTTP] File transfer channel disconnected (close=%u, retries=%u); reconnecting\n", message->closeInfo.code, message->errorInfo.retries);
                return;
            }
            {
                std::scoped_lock lock(mutex);
                const auto now = std::chrono::steady_clock::now();
                for (auto entry = transfers.begin(); entry != transfers.end();)
                {
                    if (!entry->second->busy && now - entry->second->touched > std::chrono::seconds(120)) entry = transfers.erase(entry);
                    else ++entry;
                }
            }
            if (message->type != ix::WebSocketMessageType::Message || stopping) return;
            try
            {
                if (message->str.size() > FileStream::ChunkSize + 32) throw std::runtime_error("Oversized file frame");
                nlohmann::json command;
                std::string id, block;
                if (message->binary)
                {
                    if (message->str.size() <= 32) throw std::runtime_error("Invalid binary frame");
                    id = message->str.substr(0, 32);
                    block = message->str.substr(32);
                }
                else
                {
                    if (message->str.size() > 8192) throw std::runtime_error("Oversized file command");
                    command = nlohmann::json::parse(message->str);
                    id = command.at("id").get<std::string>();
                }
                if (id.size() != 32 || id.find_first_not_of("0123456789abcdef") != std::string::npos) throw std::runtime_error("Invalid transfer ID");
                if (workers->get_tasks_total() >= 8)
                {
                    socket.send(nlohmann::json{{"id", id}, {"status", 429}, {"error", "File channel is busy"}}.dump());
                    return;
                }
                workers->detach_task(std::bind(&FileChannel::Process, this, std::move(id), std::move(command), std::move(block), message->binary, generation.load()));
            }
            catch (const std::exception &)
            {
                socket.close(1008, "Invalid file request");
            }
        }

    public:
        FileChannel() = default;
        FileChannel(const FileChannel &) = delete;
        FileChannel &operator=(const FileChannel &) = delete;
        ~FileChannel()
        {
            stopping = true;
            socket.stop();
            if (workers)
            {
                workers->purge();
                workers->wait();
            }
            Clear();
        }

        void start(const std::string &base, const std::string &deviceId, std::function<bool(std::string_view)> check)
        {
            authorized = std::move(check);
            workers.emplace(2);
            socket.setUrl("ws://" + base.substr(7) + "/connect/" + deviceId + "/files");
            socket.disablePerMessageDeflate();
            socket.setPingInterval(20);
            socket.setHandshakeTimeout(10);
            socket.enableAutomaticReconnection();
            socket.setMinWaitBetweenReconnectionRetries(1000);
            socket.setMaxWaitBetweenReconnectionRetries(15000);
            socket.setOnMessageCallback(std::bind(&FileChannel::OnMessage, this, std::placeholders::_1));
            socket.start();
            std::fprintf(stderr, "[HTTP] Files URL: %s/devices/%s/files?path=<absolute-path>\n", base.c_str(), deviceId.c_str());
        }
    };
}