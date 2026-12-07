#include "http_upstream.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <iterator>
#include <memory>
#include <string_view>
#include <utility>

#ifdef __MINGW32__
// The MinGW import library contains these functions, but its headers may omit them.
extern "C" WINSOCK_API_LINKAGE INT WSAAPI GetAddrInfoExCancel(LPHANDLE handle);
extern "C" WINSOCK_API_LINKAGE INT WSAAPI GetAddrInfoExOverlappedResult(LPOVERLAPPED overlapped);
#endif

namespace {

constexpr std::size_t max_header_bytes = 16 * 1024;
constexpr std::size_t max_response_body = 128 * 1024 * 1024;
using Clock = std::chrono::steady_clock;

class OriginSocket {
public:
    explicit OriginSocket(const ADDRINFOEXW& address)
        : socket_(socket(address.ai_family, address.ai_socktype, address.ai_protocol)) {}

    ~OriginSocket() {
        if (socket_ != INVALID_SOCKET) {
            closesocket(socket_);
        }
    }

    OriginSocket(const OriginSocket&) = delete;
    OriginSocket& operator=(const OriginSocket&) = delete;

    SOCKET get() const { return socket_; }

private:
    SOCKET socket_;
};

struct WaitContext {
    Clock::time_point deadline;
    const std::atomic_bool& stopping;
    UpstreamError deadline_error;

    void check() const {
        if (stopping) {
            throw UpstreamError::stopped;
        }
        if (Clock::now() >= deadline) {
            throw deadline_error;
        }
    }
};

using AddressList = std::unique_ptr<ADDRINFOEXW, decltype(&FreeAddrInfoExW)>;

AddressList resolve_addresses(const HttpRequest& request, const WaitContext& context) {
    const auto host = std::wstring(request.host.begin(), request.host.end());
    const auto port = std::to_wstring(request.port);
    ADDRINFOEXW hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    const std::unique_ptr<void, decltype(&CloseHandle)> event(
        CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle);
    if (!event) {
        throw UpstreamError::bad_gateway;
    }

    OVERLAPPED lookup{};
    lookup.hEvent = event.get();
    HANDLE cancellation = nullptr;
    ADDRINFOEXW* result = nullptr;
    int status = GetAddrInfoExW(host.c_str(), port.c_str(), NS_ALL, nullptr, &hints, &result,
                                nullptr, &lookup, nullptr, &cancellation);
    if (status == WSA_IO_PENDING) {
        while (!context.stopping && Clock::now() < context.deadline) {
            const auto wait = WaitForSingleObject(event.get(), 50);
            if (wait == WAIT_OBJECT_0) {
                status = GetAddrInfoExOverlappedResult(&lookup);
                break;
            }
            if (wait != WAIT_TIMEOUT) {
                break;
            }
        }
        if (status == WSA_IO_PENDING) {
            GetAddrInfoExCancel(&cancellation);
            // Completion must signal before Winsock stops using the stack variables above.
            WaitForSingleObject(event.get(), INFINITE);
        }
    }

    AddressList addresses(result, FreeAddrInfoExW);
    context.check();
    if (status != 0 || !addresses) {
        throw UpstreamError::bad_gateway;
    }
    return addresses;
}

bool wait_for_socket(SOCKET socket, bool read, const WaitContext& context) {
    while (true) {
        context.check();
        fd_set ready{};
        FD_SET(socket, &ready);
        fd_set errors{};
        FD_SET(socket, &errors);
        const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(context.deadline - Clock::now());
        const auto wait = std::clamp(remaining, std::chrono::microseconds(0), std::chrono::microseconds(100000));
        timeval timeout{0, static_cast<long>(wait.count())};
        const int result = select(0, read ? &ready : nullptr, read ? nullptr : &ready,
                                  read ? nullptr : &errors, &timeout);
        if (result != 0) {
            return result > 0 && FD_ISSET(socket, &ready);
        }
    }
}

bool connect_to(SOCKET socket, const ADDRINFOEXW& address, const WaitContext& context) {
    u_long nonblocking = 1;
    if (socket == INVALID_SOCKET || ioctlsocket(socket, FIONBIO, &nonblocking) == SOCKET_ERROR) {
        return false;
    }

    if (connect(socket, address.ai_addr, static_cast<int>(address.ai_addrlen)) == 0) {
        return true;
    }
    if (WSAGetLastError() != WSAEWOULDBLOCK) {
        return false;
    }

    try {
        if (!wait_for_socket(socket, false, context)) {
            return false;
        }
    } catch (UpstreamError error) {
        if (error == UpstreamError::bad_gateway) {
            return false;
        }
        throw;
    }

    int error = 0;
    int size = sizeof(error);
    return getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size) == 0 && error == 0;
}

void send_request(SOCKET socket, std::string_view message, const WaitContext& context) {
    while (!message.empty()) {
        if (!wait_for_socket(socket, false, context)) {
            throw UpstreamError::bad_gateway;
        }
        const int count = send(socket, message.data(), static_cast<int>(message.size()), 0);
        if (count == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) {
            continue;
        }
        if (count <= 0) {
            throw UpstreamError::bad_gateway;
        }
        message.remove_prefix(count);
    }
}

class ResponseReader {
public:
    ResponseReader(SOCKET socket, const WaitContext& context) : socket_(socket), context_(context) {}

    std::string read_until(std::string_view delimiter, std::size_t limit) {
        while (true) {
            const auto end = pending_.find(delimiter);
            if (end != std::string::npos) {
                if (end > limit) {
                    throw UpstreamError::bad_gateway;
                }
                std::string result = pending_.substr(0, end);
                pending_.erase(0, end + delimiter.size());
                return result;
            }
            if (pending_.size() >= limit + delimiter.size() || !receive()) {
                throw UpstreamError::bad_gateway;
            }
        }
    }

    void append_exact(std::string& result, std::size_t count) {
        while (count != 0) {
            if (pending_.empty() && !receive()) {
                throw UpstreamError::bad_gateway;
            }
            const auto length = std::min(count, pending_.size());
            result.append(pending_, 0, length);
            pending_.erase(0, length);
            count -= length;
        }
    }

    void append_until_close(std::string& result) {
        do {
            if (pending_.size() > max_response_body - result.size()) {
                throw UpstreamError::bad_gateway;
            }
            result += pending_;
            pending_.clear();
        } while (receive());
    }

private:
    bool receive() {
        char buffer[8192];
        while (wait_for_socket(socket_, true, context_)) {
            const int count = recv(socket_, buffer, sizeof(buffer), 0);
            if (count == 0) {
                return false;
            }
            if (count > 0) {
                pending_.append(buffer, count);
                return true;
            }
            if (WSAGetLastError() != WSAEWOULDBLOCK) {
                break;
            }
        }
        throw UpstreamError::bad_gateway;
    }

    SOCKET socket_;
    const WaitContext& context_;
    std::string pending_;
};

void append_forwarded_headers(std::string& message, const std::vector<HttpHeader>& headers, bool request) {
    const auto connection_options = HttpParser::connection_options(headers);
    constexpr std::string_view connection_fields[] = {
        "connection", "proxy-connection", "keep-alive", "proxy-authenticate", "proxy-authorization",
        "te", "trailer", "transfer-encoding", "upgrade", "content-length",
    };

    for (const auto& field : headers) {
        if (std::find(std::begin(connection_fields), std::end(connection_fields), field.name) !=
                std::end(connection_fields) ||
            std::find(connection_options.begin(), connection_options.end(), field.name) != connection_options.end() ||
            (request && (field.name == "host" || field.name == "expect"))) {
            continue;
        }
        message += field.name + ": " + field.value + "\r\n";
    }
}

std::string build_request(const HttpRequest& request) {
    const auto authority_start = request.url.find("://") + 3;
    const auto path_start = request.url.find_first_of("/?", authority_start);
    std::string path = path_start == std::string::npos ? "/" : request.url.substr(path_start);
    if (path.front() == '?') {
        path.insert(0, "/");
    }
    const auto authority = request.url.substr(authority_start, path_start - authority_start);

    std::string message = request.method + " " + path + " HTTP/1.1\r\nHost: " + authority + "\r\n";
    append_forwarded_headers(message, request.headers, true);
    const bool has_content_length = std::any_of(request.headers.begin(), request.headers.end(),
        [](const HttpHeader& field) { return field.name == "content-length"; });
    if (has_content_length) {
        message += "Content-Length: " + std::to_string(request.body.size()) + "\r\n";
    }
    message += "Via: 1.1 http-proxy\r\nConnection: close\r\n\r\n";
    message += request.body;
    return message;
}

void read_chunked_body(ResponseReader& reader, std::string& body) {
    while (true) {
        const auto line = reader.read_until("\r\n", max_header_bytes);
        const auto size = std::string_view(line).substr(0, line.find(';'));
        std::size_t length = 0;
        const char* end = size.data() + size.size();
        const auto [position, error] = std::from_chars(size.data(), end, length, 16);
        if (error != std::errc{} || position != end || length > max_response_body - body.size()) {
            throw UpstreamError::bad_gateway;
        }
        if (length == 0) {
            std::size_t trailer_bytes = 0;
            for (auto trailer = reader.read_until("\r\n", max_header_bytes); !trailer.empty();
                 trailer = reader.read_until("\r\n", max_header_bytes)) {
                trailer_bytes += trailer.size() + 2;
                if (trailer_bytes > max_header_bytes || trailer.find(':') == std::string::npos) {
                    throw UpstreamError::bad_gateway;
                }
            }
            return;
        }

        reader.append_exact(body, length);
        std::string ending;
        reader.append_exact(ending, 2);
        if (ending != "\r\n") {
            throw UpstreamError::bad_gateway;
        }
    }
}

HttpUpstreamResponse receive_response(SOCKET socket, const HttpRequest& request, const WaitContext& context) {
    ResponseReader reader(socket, context);
    HttpResponseHead response;
    do {
        context.check();
        response = HttpParser::parse_response_headers(reader.read_until("\r\n\r\n", max_header_bytes));
        if (response.status_code == 101) {
            throw UpstreamError::bad_gateway;
        }
    } while (response.status_code < 200);

    const bool has_body = request.method != "HEAD" && response.status_code != 204 && response.status_code != 304;
    std::string body;
    if (has_body) {
        if (response.chunked) {
            read_chunked_body(reader, body);
        } else if (response.content_length) {
            if (*response.content_length > max_response_body) {
                throw UpstreamError::bad_gateway;
            }
            reader.append_exact(body, *response.content_length);
        } else {
            reader.append_until_close(body);
        }
    }

    std::string headers = response.status_line + "\r\n";
    append_forwarded_headers(headers, response.headers, false);
    if (has_body) {
        headers += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    } else if (response.status_code != 204 && response.content_length) {
        headers += "Content-Length: " + std::to_string(*response.content_length) + "\r\n";
    }
    headers += "Via: " + response.status_line.substr(5, 3) + " http-proxy\r\nConnection: close\r\n\r\n";
    body.insert(0, headers);
    return {response.status_code, std::move(response.headers),
            std::make_shared<const std::string>(std::move(body))};
}

}  // namespace

HttpUpstreamResponse HttpUpstream::forward(const HttpRequest& request, int timeout_seconds,
                                           const std::atomic_bool& stopping) {
    const auto timeout = std::chrono::seconds(timeout_seconds);
    const WaitContext connecting{Clock::now() + timeout, stopping, UpstreamError::bad_gateway};
    connecting.check();

    const auto addresses = resolve_addresses(request, connecting);

    Clock::duration::rep remaining_addresses = 0;
    for (auto address = addresses.get(); address != nullptr; address = address->ai_next) {
        ++remaining_addresses;
    }

    for (auto address = addresses.get(); address != nullptr; address = address->ai_next, --remaining_addresses) {
        connecting.check();
        const auto now = Clock::now();
        const auto attempt_time = (connecting.deadline - now) / remaining_addresses;
        const WaitContext attempt{now + attempt_time, stopping, UpstreamError::bad_gateway};
        OriginSocket socket(*address);
        if (!connect_to(socket.get(), *address, attempt)) {
            continue;
        }
        const auto sent_at = Clock::now();
        const WaitContext forwarding{sent_at + timeout, stopping, UpstreamError::timeout};
        send_request(socket.get(), build_request(request), forwarding);
        try {
            auto response = receive_response(socket.get(), request, forwarding);
            response.transfer_time = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - sent_at);
            return response;
        } catch (HttpParseError) {
            throw UpstreamError::bad_gateway;
        }
    }
    throw UpstreamError::bad_gateway;
}
