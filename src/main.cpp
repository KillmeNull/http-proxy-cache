#include "admin_console.h"
#include "cache.h"
#include "config.h"
#include "logger.h"
#include "proxy_server.h"
#include "url_filter.h"

#include <cstdlib>
#include <exception>
#include <iostream>

int main(int argc, char* argv[]) {
    try {
        const Config config = parse_config(argc, argv);
        UrlFilter filter(config.blocklist_path);
        Cache cache(config.cache_ttl_seconds, config.cache_size_mb);
        Logger logger;
        const ProxyServer server(config.port, config.timeout_seconds, filter, cache, logger);
        std::cout << "Listening on 127.0.0.1:" << config.port << '\n';
        std::cout << "Type 'help' for available commands.\n";
        run_admin_console(filter, cache, logger);
        std::cout << "Exiting.\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << "Startup error: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
