#include "config.h"

#include <charconv>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace {

int parse_positive_int(std::string_view option, std::string_view value,
                       int maximum = std::numeric_limits<int>::max()) {
    int number = 0;
    const char* end = value.data() + value.size();
    auto [position, error] = std::from_chars(value.data(), end, number);

    if (error != std::errc{} || position != end || number < 1 || number > maximum) {
        throw std::invalid_argument(std::string(option) + " expects an integer from 1 to " +
                                    std::to_string(maximum));
    }

    return number;
}

}  // namespace

Config parse_config(int argc, char* argv[]) {
    Config config;

    for (int index = 1; index < argc; index += 2) {
        const std::string_view option = argv[index];
        if (index + 1 == argc || std::string_view(argv[index + 1]).substr(0, 2) == "--") {
            throw std::invalid_argument("Missing value for " + std::string(option));
        }

        const std::string_view value = argv[index + 1];
        if (option == "--port") {
            config.port = parse_positive_int(option, value, 65535);
        } else if (option == "--blocklist") {
            if (value.empty()) {
                throw std::invalid_argument("--blocklist expects a file path");
            }
            config.blocklist_path = value;
        } else if (option == "--cache-ttl") {
            config.cache_ttl_seconds = parse_positive_int(option, value);
        } else if (option == "--cache-size") {
            config.cache_size_mb = parse_positive_int(option, value);
        } else if (option == "--timeout") {
            config.timeout_seconds = parse_positive_int(option, value);
        } else {
            throw std::invalid_argument("Unknown option: " + std::string(option));
        }
    }

    return config;
}
