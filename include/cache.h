#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

struct HttpRequest;
struct HttpUpstreamResponse;

class Cache {
public:
    struct Hit {
        std::shared_ptr<const std::string> message;
        std::chrono::seconds age;
    };

    struct Lookup {
        std::optional<Hit> hit;
        std::shared_ptr<const std::string> pending_url;
    };

    struct EntryInfo {
        std::string url;
        std::size_t size;
        std::chrono::seconds remaining;
    };

    Cache(int ttl_seconds, int size_mib);

    static bool can_use(const HttpRequest& request);
    static bool invalidates_url(const HttpRequest& request, unsigned int status_code);

    Lookup lookup(const std::string& url);
    void put(const std::shared_ptr<const std::string>& pending_url, const HttpUpstreamResponse& response);
    void invalidate(const std::string& url);
    std::vector<EntryInfo> list();
    void clear();

private:
    using Clock = std::chrono::steady_clock;

    struct Entry {
        std::string url;
        std::shared_ptr<const std::string> message;
        Clock::time_point inserted;
        Clock::time_point expires;
        std::chrono::seconds initial_age;
    };

    using Entries = std::list<Entry>;

    Entries::iterator erase(Entries::iterator entry);
    void remove_expired(Clock::time_point now);

    const std::chrono::seconds ttl_;
    const std::uint64_t capacity_;
    std::uint64_t size_ = 0;
    // One distinct ticket per in-flight miss. Failed loads release their tickets automatically.
    std::list<std::weak_ptr<const std::string>> pending_;
    Entries entries_;
    std::unordered_map<std::string, Entries::iterator> by_url_;
    std::mutex mutex_;
};
