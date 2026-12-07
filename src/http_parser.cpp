#include "http_parser.h"

#include "http_text.h"

#include <algorithm>
#include <charconv>
#include <utility>

namespace {

bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

bool is_token_char(char c) {
    constexpr std::string_view punctuation = "!#$%&'*+-.^_`|~";
    return is_digit(c) || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           punctuation.find(c) != std::string_view::npos;
}

std::size_t parse_decimal(std::string_view value) {
    if (value.empty()) {
        throw HttpParseError::bad_request;
    }
    std::size_t number = 0;
    const char* end = value.data() + value.size();
    const auto [position, error] = std::from_chars(value.data(), end, number);
    if (position != end || error != std::errc{}) {
        throw HttpParseError::bad_request;
    }
    return number;
}

void parse_authority(std::string_view authority, HttpRequest& request) {
    if (authority.empty()) {
        throw HttpParseError::bad_request;
    }

    const bool ip_literal = authority.front() == '[';
    const auto host_end = ip_literal ? authority.find(']') : authority.find(':');
    if (ip_literal && host_end == std::string_view::npos) {
        throw HttpParseError::bad_request;
    }

    const auto host = ip_literal ? authority.substr(1, host_end - 1) : authority.substr(0, host_end);
    request.host = http_text::ascii_lower(host);
    const std::string_view extra_host_chars = ip_literal ? ":." : "-.";
    if (host.empty() || !std::all_of(request.host.begin(), request.host.end(), [&](char c) {
            const char last_letter = ip_literal ? 'f' : 'z';
            return is_digit(c) || (c >= 'a' && c <= last_letter) ||
                   extra_host_chars.find(c) != std::string_view::npos;
        })) {
        throw HttpParseError::bad_request;
    }

    const auto port_start = ip_literal ? host_end + 1 : host_end;
    if (port_start == std::string_view::npos || port_start == authority.size()) {
        return;
    }
    if (authority[port_start] != ':') {
        throw HttpParseError::bad_request;
    }
    const auto port = parse_decimal(authority.substr(port_start + 1));
    if (port < 1 || port > 65535) {
        throw HttpParseError::bad_request;
    }
    request.port = static_cast<unsigned int>(port);
}

void parse_request_line(std::string_view line, HttpRequest& request) {
    const auto method_end = line.find(' ');
    if (method_end == std::string_view::npos || method_end == 0) {
        throw HttpParseError::bad_request;
    }

    const auto target_end = line.find(' ', method_end + 1);
    if (target_end == std::string_view::npos || target_end == method_end + 1) {
        throw HttpParseError::bad_request;
    }

    const auto method = line.substr(0, method_end);
    const auto target = line.substr(method_end + 1, target_end - method_end - 1);
    const auto version = line.substr(target_end + 1);
    if (!std::all_of(method.begin(), method.end(), is_token_char) ||
        !std::all_of(target.begin(), target.end(), [](unsigned char c) {
            return c >= '!' && c <= '~' && c != '#' && c != '\\';
        }) || version.size() != 8 || version.substr(0, 5) != "HTTP/" ||
        !is_digit(version[5]) || version[6] != '.' || !is_digit(version[7])) {
        throw HttpParseError::bad_request;
    }
    if (version != "HTTP/1.1" || method == "CONNECT") {
        throw HttpParseError::not_implemented;
    }

    const auto scheme_end = target.find("://");
    if (scheme_end == std::string_view::npos || scheme_end == 0) {
        throw HttpParseError::bad_request;
    }
    if (http_text::ascii_lower(target.substr(0, scheme_end)) != "http") {
        throw HttpParseError::not_implemented;
    }

    const auto after_scheme = target.substr(scheme_end + 3);
    const auto path_start = after_scheme.find_first_of("/?");
    const auto authority = after_scheme.substr(0, path_start);
    parse_authority(authority, request);
    request.method = method;
    request.url = "http://";
    request.url += authority.front() == '[' ? "[" + request.host + "]" : request.host;
    if (request.port != 80) {
        request.url += ":" + std::to_string(request.port);
    }
    if (path_start == std::string_view::npos || after_scheme[path_start] == '?') {
        request.url += '/';
    }
    if (path_start != std::string_view::npos) {
        request.url += after_scheme.substr(path_start);
    }
    request.version = version;
}

bool is_field_value(std::string_view value) {
    return std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return c == '\t' || (c >= ' ' && c != 127);
    });
}

HttpHeader parse_field(std::string_view line) {
    const auto colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0) {
        throw HttpParseError::bad_request;
    }
    const auto name = line.substr(0, colon);
    const auto value = http_text::trim_spaces(line.substr(colon + 1));
    if (!std::all_of(name.begin(), name.end(), is_token_char) || !is_field_value(value)) {
        throw HttpParseError::bad_request;
    }
    return {http_text::ascii_lower(name), std::string(value)};
}

}  // namespace

HttpRequest HttpParser::parse_headers(std::string_view headers) {
    constexpr std::string_view line_end = "\r\n";
    HttpRequest request;
    auto end = headers.find(line_end);
    parse_request_line(headers.substr(0, end), request);

    bool host_seen = false;
    std::optional<std::size_t> content_length;
    bool transfer_encoding_seen = false;
    while (end != std::string_view::npos) {
        headers.remove_prefix(end + line_end.size());
        end = headers.find(line_end);
        auto field = parse_field(headers.substr(0, end));
        const auto& value = field.value;
        if (field.name == "host") {
            if (host_seen || value.empty()) {
                throw HttpParseError::bad_request;
            }
            host_seen = true;
        } else if (field.name == "content-length") {
            const auto length = parse_decimal(value);
            if (content_length && *content_length != length) {
                throw HttpParseError::bad_request;
            }
            content_length = length;
        } else if (field.name == "transfer-encoding") {
            transfer_encoding_seen = true;
        } else if (field.name == "expect") {
            if (http_text::ascii_lower(value) != "100-continue") {
                throw HttpParseError::expectation_failed;
            }
            request.expect_continue = true;
        }

        request.headers.push_back(std::move(field));
    }

    if (!host_seen || (content_length && transfer_encoding_seen)) {
        throw HttpParseError::bad_request;
    }
    if (transfer_encoding_seen) {
        throw HttpParseError::not_implemented;
    }
    request.content_length = content_length.value_or(0);
    return request;
}

HttpResponseHead HttpParser::parse_response_headers(std::string_view headers) {
    constexpr std::string_view line_end = "\r\n";
    auto end = headers.find(line_end);
    const auto line = headers.substr(0, end);
    if (line.size() < 12 || (line.substr(0, 9) != "HTTP/1.1 " && line.substr(0, 9) != "HTTP/1.0 ") ||
        (line.size() > 12 && line[12] != ' ') || !is_field_value(line)) {
        throw HttpParseError::bad_request;
    }

    HttpResponseHead response;
    response.status_code = static_cast<unsigned int>(parse_decimal(line.substr(9, 3)));
    if (response.status_code < 100 || response.status_code > 599) {
        throw HttpParseError::bad_request;
    }
    response.status_line = line;

    while (end != std::string_view::npos) {
        headers.remove_prefix(end + line_end.size());
        end = headers.find(line_end);
        auto field = parse_field(headers.substr(0, end));
        if (field.name == "content-length") {
            const auto length = parse_decimal(field.value);
            if (response.content_length && *response.content_length != length) {
                throw HttpParseError::bad_request;
            }
            response.content_length = length;
        } else if (field.name == "transfer-encoding") {
            if (response.chunked || http_text::ascii_lower(field.value) != "chunked") {
                throw HttpParseError::not_implemented;
            }
            response.chunked = true;
        }
        response.headers.push_back(std::move(field));
    }

    if (response.chunked && response.content_length) {
        throw HttpParseError::bad_request;
    }
    return response;
}

std::vector<std::string> HttpParser::connection_options(const std::vector<HttpHeader>& headers) {
    std::vector<std::string> options;
    for (const auto& field : headers) {
        if (field.name != "connection" && field.name != "proxy-connection") {
            continue;
        }
        std::string_view list = field.value;
        while (!list.empty()) {
            const auto comma = list.find(',');
            const auto option = http_text::trim_spaces(list.substr(0, comma));
            if (!option.empty()) {
                options.push_back(http_text::ascii_lower(option));
            }
            if (comma == std::string_view::npos) {
                break;
            }
            list.remove_prefix(comma + 1);
        }
    }
    return options;
}
