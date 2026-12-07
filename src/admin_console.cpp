#include "admin_console.h"

#include "cache.h"
#include "logger.h"
#include "url_filter.h"

#include <exception>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <windows.h>

namespace {

void clear_console() {
    const HANDLE console = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode;
    if (!GetConsoleMode(console, &mode) ||
        !SetConsoleMode(console, mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
        return;
    }

    std::cout << "\x1b[2J\x1b[3J\x1b[H" << std::flush;
    SetConsoleMode(console, mode);
}

void run_block_command(std::istringstream& input, UrlFilter& filter) {
    std::string action;
    std::string domain;
    input >> action;

    if (action == "list" && !(input >> domain)) {
        const auto domains = filter.list();
        if (domains.empty()) {
            std::cout << "Blocklist is empty.\n";
        }
        for (const auto& entry : domains) {
            std::cout << entry << '\n';
        }
        return;
    }

    std::string extra;
    if ((action != "add" && action != "remove") || !(input >> domain) || (input >> extra)) {
        std::cout << "Use 'block add <domain>', 'block remove <domain>' or 'block list'.\n";
        return;
    }

    try {
        if (action == "add") {
            std::cout << (filter.add(domain) ? "Domain added to blocklist.\n" : "Domain is already in blocklist.\n");
        } else {
            std::cout << (filter.remove(domain) ? "Domain removed from blocklist.\n" : "Domain is not in blocklist.\n");
        }
    } catch (const std::exception& error) {
        std::cout << "Blocklist error: " << error.what() << '\n';
    }
}

void run_cache_command(std::istringstream& input, Cache& cache) {
    std::string action;
    std::string extra;
    if (!(input >> action) || (input >> extra) || (action != "list" && action != "clear")) {
        std::cout << "Use 'cache list' or 'cache clear'.\n";
        return;
    }

    if (action == "clear") {
        cache.clear();
        std::cout << "Cache cleared.\n";
        return;
    }

    const auto entries = cache.list();
    if (entries.empty()) {
        std::cout << "Cache is empty.\n";
    }
    for (const auto& entry : entries) {
        std::cout << entry.url << " | " << entry.size << " B | " << entry.remaining.count() << " s\n";
    }
}

void print_stats(const Logger& logger) {
    const auto stats = logger.stats();
    const auto total = stats.total();
    const double percentage = total == 0 ? 0.0 : 100.0 * static_cast<double>(stats.hits) / total;
    std::ostringstream output;
    output << "Requests: " << total << " | HIT: " << stats.hits << " (" << std::fixed
           << std::setprecision(1) << percentage << "%) | MISS: " << stats.misses
           << " | BLOCKED: " << stats.blocked << " | ERROR: " << stats.errors << '\n';
    if (stats.log_write_failed) {
        output << "Could not write to proxy.log.\n";
    }
    std::cout << output.str();
}

}  // namespace

void run_admin_console(UrlFilter& filter, Cache& cache, Logger& logger) {
    std::string line;

    while (std::cout << "> " && std::getline(std::cin, line)) {
        std::istringstream input(line);
        std::string command;
        if (!(input >> command)) {
            continue;
        }
        if (command == "block") {
            run_block_command(input, filter);
            continue;
        }
        if (command == "cache") {
            run_cache_command(input, cache);
            continue;
        }

        std::string argument;
        if (input >> argument) {
            std::cout << "Unexpected argument. Type 'help' for available commands.\n";
        } else if (command == "help") {
            std::cout << "help                   Show available commands\n"
                      << "block add <domain>     Add a domain to the blocklist\n"
                      << "block remove <domain>  Remove a domain from the blocklist\n"
                      << "block list             Show blocked domains\n"
                      << "cache list             Show cached URLs, sizes and remaining lifetimes\n"
                      << "cache clear            Remove all cached responses\n"
                      << "stats                  Show request counts and cache hit rate\n"
                      << "watch                  Show new log entries until Enter\n"
                      << "clear                  Clear the console output\n"
                      << "quit                   Exit the program\n";
        } else if (command == "stats") {
            print_stats(logger);
        } else if (command == "watch") {
            logger.start_watch();
            std::getline(std::cin, line);
            logger.stop_watch();
        } else if (command == "clear") {
            clear_console();
        } else if (command == "quit") {
            break;
        } else {
            std::cout << "Unknown command. Type 'help' for available commands.\n";
        }
    }
}
