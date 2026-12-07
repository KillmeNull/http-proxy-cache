#pragma once

#include <filesystem>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

class UrlFilter {
public:
    explicit UrlFilter(const std::filesystem::path& blocklist_path);

    bool is_blocked(std::string_view host) const;
    bool add(std::string_view domain);
    bool remove(std::string_view domain);
    std::vector<std::string> list() const;

private:
    using Domains = std::set<std::string, std::less<>>;

    void save(const Domains& domains) const;

    std::filesystem::path path_;
    Domains domains_;
    mutable std::mutex mutex_;
};
