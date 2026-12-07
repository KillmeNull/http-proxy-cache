#include "cache.h"

#include "http_text.h"
#include "http_upstream.h"

#include <algorithm>
#include <charconv>
#include <ctime>
#include <iomanip>
#include <iterator>
#include <locale>
#include <sstream>
#include <string_view>

namespace {

std::optional<std::chrono::seconds> parse_seconds(std::string_view value) {
    value = http_text::trim_spaces(value);
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
        value = value.substr(1, value.size() - 2);
    }
    if (value.empty()) {
        return std::nullopt;
    }
    unsigned int seconds = 0;
    const char* end = value.data() + value.size();
    const auto [position, error] = std::from_chars(value.data(), end, seconds);
    if (error != std::errc{} || position != end) {
        return std::nullopt;
    }
    return std::chrono::seconds(seconds);
}

std::size_t next_directive(std::string_view value) {
    bool quoted = false;
    for (std::size_t index = 0; index < value.size(); ++index) {
        if (value[index] == '"') {
            quoted = !quoted;
        } else if (quoted && value[index] == '\\') {
            ++index;
        } else if (!quoted && value[index] == ',') {
            return index;
        }
    }
    return std::string_view::npos;
}

struct CacheControl {
    bool usable = true;
    std::optional<std::chrono::seconds> max_age;
    std::optional<std::chrono::seconds> shared_max_age;
};

void read_cache_control(std::string_view directives, CacheControl& control) {
    while (!directives.empty()) {
        const auto comma = next_directive(directives);
        const auto directive = http_text::trim_spaces(directives.substr(0, comma));
        const auto equals = directive.find('=');
        const auto name = http_text::ascii_lower(http_text::trim_spaces(directive.substr(0, equals)));

        if (name == "private" || name == "no-store" || name == "no-cache") {
            control.usable = false;
            return;
        }
        if (name == "max-age" || name == "s-maxage") {
            auto& lifetime = name == "s-maxage" ? control.shared_max_age : control.max_age;
            const auto seconds = equals == std::string_view::npos
                ? std::nullopt : parse_seconds(directive.substr(equals + 1));
            if (!seconds || lifetime) {
                control.usable = false;
                return;
            }
            lifetime = seconds;
        }
        if (comma == std::string_view::npos) {
            return;
        }
        directives.remove_prefix(comma + 1);
    }
}

struct Lifetime {
    std::chrono::seconds remaining;
    std::chrono::seconds initial_age;
};

// Dates are UTC. Decline to cache an unrecognised date rather than treating it as new.
std::optional<std::chrono::seconds> apparent_age(const std::string& date) {
    std::tm fields{};
    std::istringstream input(date);
    input.imbue(std::locale::classic());
    input >> std::get_time(&fields, "%a, %d %b %Y %H:%M:%S GMT");
    if (input.fail() || input.peek() != std::char_traits<char>::eof()) {
        return std::nullopt;
    }
    const auto timestamp = _mkgmtime64(&fields);
    if (timestamp < 0) {
        return std::nullopt;
    }
    return std::chrono::seconds(std::max<__time64_t>(0, _time64(nullptr) - timestamp));
}

std::optional<Lifetime> cache_lifetime(const HttpUpstreamResponse& response, std::chrono::seconds ttl) {
    if (response.status_code != 200) {
        return std::nullopt;
    }

    CacheControl control;
    std::chrono::seconds age(0);
    std::chrono::seconds from_date(0);
    bool has_expires = false;
    for (const auto& header : response.headers) {
        if (header.name == "vary" || header.name == "set-cookie" || header.name == "content-range") {
            return std::nullopt;
        }
        if (header.name == "cache-control") {
            read_cache_control(header.value, control);
        } else if (header.name == "age") {
            const auto parsed = parse_seconds(header.value);
            if (!parsed) {
                return std::nullopt;
            }
            age = std::max(age, *parsed);
        } else if (header.name == "date") {
            const auto parsed = apparent_age(header.value);
            if (!parsed) {
                return std::nullopt;
            }
            from_date = std::max(from_date, *parsed);
        } else if (header.name == "expires") {
            has_expires = true;
        }
    }

    const auto origin_limit = control.shared_max_age ? control.shared_max_age : control.max_age;
    if (!control.usable || (!origin_limit && has_expires)) {
        return std::nullopt;
    }
    age = std::max(from_date, age + response.transfer_time);
    const auto remaining = origin_limit ? std::min(ttl, *origin_limit - age) : ttl;
    if (remaining <= std::chrono::seconds(0)) {
        return std::nullopt;
    }
    return Lifetime{remaining, age};
}

}  // namespace

Cache::Cache(int ttl_seconds, int size_mib)
    : ttl_(ttl_seconds), capacity_(static_cast<std::uint64_t>(size_mib) * 1024 * 1024) {}

bool Cache::can_use(const HttpRequest& request) {
    if (request.method != "GET" || !request.body.empty()) {
        return false;
    }
    return std::none_of(request.headers.begin(), request.headers.end(), [](const HttpHeader& field) {
        return field.name == "authorization" || field.name == "cookie" || field.name == "range" ||
               field.name == "cache-control" || field.name == "pragma" || field.name.compare(0, 3, "if-") == 0;
    });
}

bool Cache::invalidates_url(const HttpRequest& request, unsigned int status_code) {
    return status_code >= 200 && status_code < 400 && request.method != "GET" &&
           request.method != "HEAD" && request.method != "OPTIONS" && request.method != "TRACE";
}

Cache::Lookup Cache::lookup(const std::string& url) {
    const std::lock_guard<std::mutex> guard(mutex_);
    const auto found = by_url_.find(url);
    const auto now = Clock::now();
    if (found != by_url_.end()) {
        const auto entry = found->second;
        if (entry->expires > now) {
            entries_.splice(entries_.begin(), entries_, entry);
            const auto residence = std::chrono::duration_cast<std::chrono::seconds>(now - entry->inserted);
            return {Hit{entry->message, entry->initial_age + residence}, nullptr};
        }
        erase(entry);
    }
    pending_.remove_if([](const auto& ticket) { return ticket.expired(); });
    auto ticket = std::make_shared<const std::string>(url);
    pending_.push_back(ticket);
    return {std::nullopt, ticket};
}

void Cache::put(const std::shared_ptr<const std::string>& pending_url, const HttpUpstreamResponse& response) {
    const auto bytes = response.message->size();
    const auto lifetime = cache_lifetime(response, ttl_);
    if (bytes > capacity_ || !lifetime) {
        return;
    }

    const std::lock_guard<std::mutex> guard(mutex_);
    const auto pending = std::find_if(pending_.begin(), pending_.end(),
        [&](const auto& ticket) { return ticket.lock() == pending_url; });
    if (!pending_url || pending == pending_.end()) {
        return;
    }
    pending_.erase(pending);
    const auto& url = *pending_url;
    const auto now = Clock::now();
    remove_expired(now);

    const auto existing = by_url_.find(url);
    if (existing != by_url_.end()) {
        erase(existing->second);
    }
    while (size_ > capacity_ - bytes) {
        erase(std::prev(entries_.end()));
    }

    entries_.push_front({url, response.message, now, now + lifetime->remaining, lifetime->initial_age});
    try {
        by_url_.emplace(url, entries_.begin());
    } catch (...) {
        entries_.pop_front();
        throw;
    }
    size_ += bytes;
}

void Cache::invalidate(const std::string& url) {
    const std::lock_guard<std::mutex> guard(mutex_);
    pending_.remove_if([&](const auto& ticket) {
        const auto key = ticket.lock();
        return !key || *key == url;
    });
    const auto found = by_url_.find(url);
    if (found != by_url_.end()) {
        erase(found->second);
    }
}

std::vector<Cache::EntryInfo> Cache::list() {
    const std::lock_guard<std::mutex> guard(mutex_);
    const auto now = Clock::now();
    remove_expired(now);

    std::vector<EntryInfo> result;
    result.reserve(entries_.size());
    for (const auto& entry : entries_) {
        result.push_back({entry.url, entry.message->size(), std::chrono::ceil<std::chrono::seconds>(entry.expires - now)});
    }
    return result;
}

void Cache::clear() {
    const std::lock_guard<std::mutex> guard(mutex_);
    pending_.clear();
    by_url_.clear();
    entries_.clear();
    size_ = 0;
}

Cache::Entries::iterator Cache::erase(Entries::iterator entry) {
    size_ -= entry->message->size();
    by_url_.erase(entry->url);
    return entries_.erase(entry);
}

void Cache::remove_expired(Clock::time_point now) {
    for (auto entry = entries_.begin(); entry != entries_.end();) {
        if (entry->expires <= now) {
            entry = erase(entry);
        } else {
            ++entry;
        }
    }
}
