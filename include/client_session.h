#pragma once

#include <winsock2.h>

#include <atomic>
#include <chrono>

class Cache;
class Logger;
class UrlFilter;
struct RequestRecord;

class ClientSession {
public:
    explicit ClientSession(SOCKET socket);
    ~ClientSession();

    ClientSession(const ClientSession&) = delete;
    ClientSession& operator=(const ClientSession&) = delete;

    void handle(const std::atomic_bool& stopping, const UrlFilter& filter, Cache& cache,
                Logger& logger, int timeout_seconds);

private:
    bool handle_request(const std::atomic_bool& stopping, const UrlFilter& filter, Cache& cache,
                        int timeout_seconds, RequestRecord& record,
                        std::chrono::steady_clock::time_point& received_at);

    SOCKET socket_;
};
