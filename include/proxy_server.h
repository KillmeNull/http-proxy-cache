#pragma once

#include <winsock2.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <mutex>
#include <thread>

class Cache;
class Logger;
class UrlFilter;

class ProxyServer {
public:
    ProxyServer(int port, int timeout_seconds, const UrlFilter& filter, Cache& cache, Logger& logger);
    ~ProxyServer();

    ProxyServer(const ProxyServer&) = delete;
    ProxyServer& operator=(const ProxyServer&) = delete;

private:
    static constexpr std::size_t worker_count = 10;

    void serve_clients();
    SOCKET accept_client();
    void stop_workers();

    const UrlFilter& filter_;
    Cache& cache_;
    Logger& logger_;
    int timeout_seconds_;
    SOCKET listener_ = INVALID_SOCKET;
    std::atomic_bool stopping_{false};
    std::mutex accept_mutex_;
    std::array<std::thread, worker_count> workers_;
};
