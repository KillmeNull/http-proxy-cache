#pragma once

#include <string>
#include <string_view>

namespace http_text {

inline std::string_view trim_spaces(std::string_view value) {
    const auto start = value.find_first_not_of(" \t");
    if (start == std::string_view::npos) {
        return {};
    }
    return value.substr(start, value.find_last_not_of(" \t") - start + 1);
}

inline std::string ascii_lower(std::string_view value) {
    std::string lower(value);
    for (char& c : lower) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c + ('a' - 'A'));
        }
    }
    return lower;
}

}  // namespace http_text
