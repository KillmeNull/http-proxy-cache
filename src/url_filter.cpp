#include "url_filter.h"

#include <windows.h>

#include <algorithm>
#include <fstream>
#include <stdexcept>
#include <system_error>

namespace {

std::string domain_key(std::string_view domain) {
    if (!domain.empty() && domain.back() == '.') {
        domain.remove_suffix(1);
    }
    std::string key(domain);
    for (char& c : key) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c + ('a' - 'A'));
        }
    }
    return key;
}

std::string validated_domain(std::string_view domain) {
    auto key = domain_key(domain);
    if (key.empty() || key.size() > 253) {
        throw std::invalid_argument("Expected a domain name, for example example.com.");
    }

    std::string_view labels = key;
    while (!labels.empty()) {
        const auto dot = labels.find('.');
        const auto label = labels.substr(0, dot);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-' ||
            !std::all_of(label.begin(), label.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
            })) {
            throw std::invalid_argument("Expected a domain name, for example example.com.");
        }
        if (dot == std::string_view::npos) {
            return key;
        }
        labels.remove_prefix(dot + 1);
    }

    throw std::invalid_argument("Expected a domain name, for example example.com.");
}

}  // namespace

UrlFilter::UrlFilter(const std::filesystem::path& blocklist_path)
    : path_(std::filesystem::absolute(blocklist_path)) {
    if (!std::filesystem::exists(path_)) {
        std::ofstream file(path_, std::ios::app);
        if (!file) {
            throw std::runtime_error("Could not create blocklist: " + path_.string());
        }
    }

    std::ifstream file(path_);
    if (!file) {
        throw std::runtime_error("Could not open blocklist: " + path_.string());
    }

    std::string line;
    std::size_t line_number = 0;
    while (std::getline(file, line)) {
        ++line_number;
        if (line_number == 1 && line.compare(0, 3, "\xef\xbb\xbf") == 0) {
            line.erase(0, 3);
        }
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos) {
            continue;
        }
        const auto last = line.find_last_not_of(" \t\r");
        try {
            domains_.insert(validated_domain(std::string_view(line).substr(first, last - first + 1)));
        } catch (const std::invalid_argument&) {
            throw std::runtime_error("Invalid domain on blocklist line " + std::to_string(line_number));
        }
    }
    if (!file.eof() || file.bad()) {
        throw std::runtime_error("Could not read blocklist: " + path_.string());
    }
}

bool UrlFilter::is_blocked(std::string_view host) const {
    const auto key = domain_key(host);
    std::string_view suffix = key;
    const std::lock_guard<std::mutex> guard(mutex_);
    while (!suffix.empty()) {
        if (domains_.find(suffix) != domains_.end()) {
            return true;
        }
        const auto dot = suffix.find('.');
        if (dot == std::string_view::npos) {
            break;
        }
        suffix.remove_prefix(dot + 1);
    }
    return false;
}

bool UrlFilter::add(std::string_view domain) {
    const auto key = validated_domain(domain);
    const std::lock_guard<std::mutex> guard(mutex_);
    if (domains_.find(key) != domains_.end()) {
        return false;
    }
    auto updated = domains_;
    updated.insert(key);
    save(updated);
    domains_.swap(updated);
    return true;
}

bool UrlFilter::remove(std::string_view domain) {
    const auto key = validated_domain(domain);
    const std::lock_guard<std::mutex> guard(mutex_);
    if (domains_.find(key) == domains_.end()) {
        return false;
    }
    auto updated = domains_;
    updated.erase(key);
    save(updated);
    domains_.swap(updated);
    return true;
}

std::vector<std::string> UrlFilter::list() const {
    const std::lock_guard<std::mutex> guard(mutex_);
    return {domains_.begin(), domains_.end()};
}

void UrlFilter::save(const Domains& domains) const {
    wchar_t temporary_name[MAX_PATH]{};
    if (GetTempFileNameW(path_.parent_path().c_str(), L"blk", 0, temporary_name) == 0) {
        const auto code = static_cast<int>(GetLastError());
        throw std::system_error(code, std::system_category(), "Could not prepare blocklist update");
    }

    const std::filesystem::path temporary_path(temporary_name);
    try {
        std::ofstream file(temporary_path);
        for (const auto& domain : domains) {
            file << domain << '\n';
        }
        file.close();
        if (!file) {
            throw std::runtime_error("Could not write blocklist: " + path_.string());
        }
        std::filesystem::rename(temporary_path, path_);
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove(temporary_path, ignored);
        throw;
    }
}
