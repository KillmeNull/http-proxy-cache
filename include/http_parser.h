#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct HttpHeader {
    std::string name;
    std::string value;
};

struct HttpRequest {
    std::string method;
    std::string url;
    std::string version;
    std::string host;
    unsigned int port = 80;
    std::vector<HttpHeader> headers;
    std::size_t content_length = 0;
    bool expect_continue = false;
    std::string body;
};

struct HttpResponseHead {
    std::string status_line;
    unsigned int status_code = 0;
    std::vector<HttpHeader> headers;
    std::optional<std::size_t> content_length;
    bool chunked = false;
};

enum class HttpParseError {
    bad_request,
    not_implemented,
    expectation_failed,
};

class HttpParser {
public:
    static HttpRequest parse_headers(std::string_view headers);
    static HttpResponseHead parse_response_headers(std::string_view headers);
    static std::vector<std::string> connection_options(const std::vector<HttpHeader>& headers);
};
