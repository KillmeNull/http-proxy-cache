#pragma once

#include <string>

struct Config {
    int port = 8080;
    std::string blocklist_path = "blocked.txt";
    int cache_ttl_seconds = 300;
    int cache_size_mb = 100;
    int timeout_seconds = 10;
};

Config parse_config(int argc, char* argv[]);
