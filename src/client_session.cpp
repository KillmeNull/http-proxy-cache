#include "client_session.h"

#include "cache.h"
#include "http_parser.h"
#include "http_upstream.h"
#include "logger.h"
#include "url_filter.h"

#include <ws2tcpip.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace {

constexpr std::size_t max_header_bytes = 16 * 1024;
constexpr std::size_t max_body_bytes = 1024 * 1024;
using Clock = std::chrono::steady_clock;

bool receive_more(SOCKET socket, std::string& bytes, std::size_t limit,
                  Clock::time_point deadline, const std::atomic_bool& stopping) {
    char buffer[4096];
    while (!stopping && Clock::now() < deadline) {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(socket, &readable);
        timeval timeout{0, 100000};
        const int ready = select(0, &readable, nullptr, nullptr, &timeout);
        if (ready == SOCKET_ERROR) {
            return false;
        }
        if (ready == 0) {
            continue;
        }

        const auto capacity = std::min(sizeof(buffer), limit - bytes.size());
        const int received = recv(socket, buffer, static_cast<int>(capacity), 0);
        if (received <= 0) {
            return false;
        }

        bytes.append(buffer, received);
        return true;
    }

    return false;
}

std::optional<std::size_t> receive_headers(SOCKET socket, std::string& bytes,
                                           Clock::time_point deadline, const std::atomic_bool& stopping) {
    while (bytes.size() < max_header_bytes) {
        const auto search_start = bytes.size() > 3 ? bytes.size() - 3 : 0;
        if (!receive_more(socket, bytes, max_header_bytes, deadline, stopping)) {
            break;
        }
        const auto end = bytes.find("\r\n\r\n", search_start);
        if (end != std::string::npos) {
            return end;
        }
    }
    return std::nullopt;
}

struct SentResponse {
    std::size_t bytes = 0;
    bool complete = false;
};

SentResponse send_all(SOCKET socket, std::string_view data, const std::atomic_bool& stopping) {
    const auto total = data.size();
    while (!stopping && !data.empty()) {
        const int count = send(socket, data.data(), static_cast<int>(data.size()), 0);
        if (count <= 0) {
            break;
        }
        data.remove_prefix(count);
    }
    return {total - data.size(), data.empty()};
}

void note_response(RequestRecord& entry, RequestResult result, unsigned int status, SentResponse sent) {
    entry.result = sent.complete ? result : RequestResult::error;
    entry.status = sent.bytes == 0 ? 0 : status;
    entry.response_bytes = sent.bytes;
}

void send_response(SOCKET socket, RequestRecord& entry, unsigned int status, std::string_view reason,
                   std::string_view body, const std::atomic_bool& stopping,
                   RequestResult result = RequestResult::error, std::string_view content_type = "text/plain") {
    std::string response = "HTTP/1.1 " + std::to_string(status) + " ";
    response += reason;
    response += "\r\nContent-Type: ";
    response += content_type;
    response += "\r\nConnection: close\r\nContent-Length: " +
                std::to_string(body.size()) + "\r\n\r\n";
    if (entry.method != "HEAD") {
        response += body;
    }
    note_response(entry, result, status, send_all(socket, response, stopping));
}

SentResponse send_cached(SOCKET socket, const Cache::Hit& hit, const std::atomic_bool& stopping) {
    const std::string_view message = *hit.message;
    const auto header_end = message.find("\r\n\r\n");
    std::string_view fields = message.substr(0, header_end);
    std::string updated;
    while (!fields.empty()) {
        const auto end = fields.find("\r\n");
        const auto line = fields.substr(0, end);
        if (line.substr(0, 5) != "age: ") {
            updated += line;
            updated += "\r\n";
        }
        if (end == std::string_view::npos) {
            break;
        }
        fields.remove_prefix(end + 2);
    }
    updated += "Age: " + std::to_string(hit.age.count()) + "\r\n\r\n";

    const auto head = send_all(socket, updated, stopping);
    if (!head.complete) {
        return head;
    }
    const auto body = send_all(socket, message.substr(header_end + 4), stopping);
    return {head.bytes + body.bytes, body.complete};
}

std::string peer_ip(SOCKET socket) {
    sockaddr_in address{};
    int address_size = sizeof(address);
    char ip[INET_ADDRSTRLEN]{};
    if (getpeername(socket, reinterpret_cast<sockaddr*>(&address), &address_size) == 0 &&
        InetNtopA(AF_INET, &address.sin_addr, ip, sizeof(ip))) {
        return ip;
    }
    return "-";
}

void capture_request_line(std::string_view bytes, RequestRecord& record) {
    const auto line = bytes.substr(0, bytes.find("\r\n"));
    const auto first = line.find(' ');
    if (first == std::string_view::npos || first == 0) {
        return;
    }
    record.method = line.substr(0, first);

    const auto rest = line.substr(first + 1);
    const auto target = rest.substr(0, rest.find(' '));
    if (!target.empty()) {
        record.url = target;
    }
}

}  // namespace

ClientSession::ClientSession(SOCKET socket) : socket_(socket) {}

ClientSession::~ClientSession() {
    closesocket(socket_);
}

void ClientSession::handle(const std::atomic_bool& stopping, const UrlFilter& filter,
                           Cache& cache, Logger& logger, int timeout_seconds) {
    auto received_at = Clock::now();
    RequestRecord entry;
    entry.client_ip = peer_ip(socket_);
    if (handle_request(stopping, filter, cache, timeout_seconds, entry, received_at)) {
        entry.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - received_at);
        logger.record(entry);
    }
}

bool ClientSession::handle_request(const std::atomic_bool& stopping, const UrlFilter& filter,
                                   Cache& cache, int timeout_seconds, RequestRecord& entry,
                                   Clock::time_point& received_at) {
    const DWORD send_timeout_ms = 500;
    if (setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO,
                   reinterpret_cast<const char*>(&send_timeout_ms), sizeof(send_timeout_ms)) == SOCKET_ERROR) {
        return false;
    }

    const auto deadline = Clock::now() + std::chrono::seconds(5);
    std::string bytes;
    const auto headers_end = receive_headers(socket_, bytes, deadline, stopping);
    if (bytes.empty()) {
        return false;
    }
    if (headers_end) {
        received_at = Clock::now();
    }
    capture_request_line(bytes, entry);
    if (!headers_end) {
        send_response(socket_, entry, 400, "Bad Request", "Incomplete or oversized headers.\n", stopping);
        return true;
    }

    HttpRequest request;
    try {
        request = HttpParser::parse_headers(std::string_view(bytes).substr(0, *headers_end));
    } catch (HttpParseError error) {
        switch (error) {
        case HttpParseError::bad_request:
            send_response(socket_, entry, 400, "Bad Request", "Invalid HTTP request.\n", stopping);
            break;
        case HttpParseError::not_implemented:
            send_response(socket_, entry, 501, "Not Implemented", "This request format is not supported.\n", stopping);
            break;
        case HttpParseError::expectation_failed:
            send_response(socket_, entry, 417, "Expectation Failed", "Unsupported Expect header.\n", stopping);
            break;
        }
        return true;
    }

    if (request.content_length > max_body_bytes) {
        send_response(socket_, entry, 413, "Content Too Large", "Request body exceeds 1 MiB.\n", stopping);
        return true;
    }

    const auto body_start = *headers_end + 4;
    const auto request_end = body_start + request.content_length;
    const bool awaiting_body = bytes.size() < request_end;
    if (request.expect_continue && awaiting_body &&
        !send_all(socket_, "HTTP/1.1 100 Continue\r\n\r\n", stopping).complete) {
        return true;
    }
    while (bytes.size() < request_end) {
        if (!receive_more(socket_, bytes, request_end, deadline, stopping)) {
            send_response(socket_, entry, 400, "Bad Request", "Incomplete request body.\n", stopping);
            return true;
        }
    }
    if (awaiting_body) {
        received_at = Clock::now();
    }
    request.body = bytes.substr(body_start, request.content_length);

    if (filter.is_blocked(request.host)) {
        constexpr std::string_view denied_page = "<!doctype html><html lang=\"en\"><head>"
                                                "<title>Access Denied</title></head>"
                                                "<body><h1>Access Denied</h1></body></html>\n";
        send_response(socket_, entry, 403, "Forbidden", denied_page, stopping, RequestResult::blocked, "text/html");
        return true;
    }

    const bool cacheable_request = Cache::can_use(request);
    std::shared_ptr<const std::string> pending_url;
    if (cacheable_request) {
        const auto lookup = cache.lookup(request.url);
        if (lookup.hit) {
            note_response(entry, RequestResult::hit, 200, send_cached(socket_, *lookup.hit, stopping));
            return true;
        }
        pending_url = lookup.pending_url;
    }

    try {
        const auto response = HttpUpstream::forward(request, timeout_seconds, stopping);
        if (cacheable_request) {
            cache.put(pending_url, response);
        } else if (Cache::invalidates_url(request, response.status_code)) {
            cache.invalidate(request.url);
        }
        note_response(entry, RequestResult::miss, response.status_code, send_all(socket_, *response.message, stopping));
    } catch (UpstreamError error) {
        if (error == UpstreamError::timeout) {
            send_response(socket_, entry, 504, "Gateway Timeout", "The web server did not respond in time.\n", stopping);
        } else if (error == UpstreamError::bad_gateway) {
            send_response(socket_, entry, 502, "Bad Gateway", "Could not get a valid response from the web server.\n", stopping);
        }
    }
    return true;
}
