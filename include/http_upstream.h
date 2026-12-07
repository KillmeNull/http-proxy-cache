#pragma once

#include "http_parser.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

struct HttpUpstreamResponse {
    unsigned int status_code;
    std::vector<HttpHeader> headers;
    std::shared_ptr<const std::string> message;
    std::chrono::seconds transfer_time{};
};

enum class UpstreamError {
    bad_gateway,
    timeout,
    stopped,
};

class HttpUpstream {
public:
    static HttpUpstreamResponse forward(const HttpRequest& request, int timeout_seconds,
                                        const std::atomic_bool& stopping);
};
