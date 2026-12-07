#include "logger.h"

#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>

namespace {

const char* name_of(RequestResult result) {
    switch (result) {
    case RequestResult::hit: return "HIT";
    case RequestResult::miss: return "MISS";
    case RequestResult::blocked: return "BLOCKED";
    case RequestResult::error: return "ERROR";
    }
    return "ERROR";
}

std::string log_field(std::string value) {
    for (char& c : value) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte <= ' ' || byte >= 127) {
            c = '?';
        }
    }
    return value;
}

}  // namespace

Logger::Logger() : file_("proxy.log", std::ios::app) {
    if (!file_) {
        throw std::runtime_error("Could not open proxy.log for writing.");
    }
}

void Logger::record(const RequestRecord& entry) {
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm local{};
    localtime_s(&local, &now);

    std::ostringstream formatted;
    formatted << '[' << std::put_time(&local, "%Y-%m-%d %H:%M:%S") << "] "
              << entry.client_ip << ' ' << log_field(entry.method) << ' ' << log_field(entry.url) << ' '
              << name_of(entry.result) << ' ' << entry.status << ' ' << entry.response_bytes << " B "
              << entry.elapsed.count() << " ms\n";
    const auto line = formatted.str();

    const std::lock_guard<std::mutex> guard(mutex_);
    switch (entry.result) {
    case RequestResult::hit: ++stats_.hits; break;
    case RequestResult::miss: ++stats_.misses; break;
    case RequestResult::blocked: ++stats_.blocked; break;
    case RequestResult::error: ++stats_.errors; break;
    }

    file_ << line << std::flush;
    stats_.log_write_failed = !file_;
    if (watching_) {
        std::cout << line << std::flush;
    }
}

RequestStats Logger::stats() const {
    const std::lock_guard<std::mutex> guard(mutex_);
    return stats_;
}

void Logger::start_watch() {
    const std::lock_guard<std::mutex> guard(mutex_);
    watching_ = true;
    std::cout << "Watch mode. Press Enter to exit.\n" << std::flush;
}

void Logger::stop_watch() {
    const std::lock_guard<std::mutex> guard(mutex_);
    watching_ = false;
}
