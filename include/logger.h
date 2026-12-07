#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>

enum class RequestResult {
    hit,
    miss,
    blocked,
    error,
};

struct RequestRecord {
    std::string client_ip = "-";
    std::string method = "-";
    std::string url = "-";
    RequestResult result = RequestResult::error;
    unsigned int status = 0;
    std::size_t response_bytes = 0;
    std::chrono::milliseconds elapsed{0};
};

struct RequestStats {
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t blocked = 0;
    std::uint64_t errors = 0;
    bool log_write_failed = false;

    std::uint64_t total() const { return hits + misses + blocked + errors; }
};

class Logger {
public:
    Logger();

    void record(const RequestRecord& record);
    RequestStats stats() const;
    void start_watch();
    void stop_watch();

private:
    std::ofstream file_;
    RequestStats stats_;
    bool watching_ = false;
    mutable std::mutex mutex_;
};
