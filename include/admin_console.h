#pragma once

class Cache;
class Logger;
class UrlFilter;

void run_admin_console(UrlFilter& filter, Cache& cache, Logger& logger);
