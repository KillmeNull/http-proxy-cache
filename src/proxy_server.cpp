#include "proxy_server.h"

#include "client_session.h"

#include <stdexcept>
#include <string>

namespace {

std::runtime_error socket_error(const std::string& operation, int code) {
    return std::runtime_error(operation + " failed (Winsock error " +
                              std::to_string(code) + ")");
}

}  // namespace

ProxyServer::ProxyServer(int port, int timeout_seconds, const UrlFilter& filter, Cache& cache, Logger& logger)
    : filter_(filter), cache_(cache), logger_(logger), timeout_seconds_(timeout_seconds) {
    WSADATA data{};
    const int startup_error = WSAStartup(MAKEWORD(2, 2), &data);
    if (startup_error != 0) {
        throw socket_error("WSAStartup", startup_error);
    }

    try {
        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener_ == INVALID_SOCKET) {
            throw socket_error("socket", WSAGetLastError());
        }

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(static_cast<u_short>(port));

        if (bind(listener_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR) {
            const int code = WSAGetLastError();
            throw socket_error("bind 127.0.0.1:" + std::to_string(port), code);
        }

        if (listen(listener_, SOMAXCONN) == SOCKET_ERROR) {
            throw socket_error("listen", WSAGetLastError());
        }

        for (auto& worker : workers_) {
            worker = std::thread(&ProxyServer::serve_clients, this);
        }
    } catch (...) {
        stop_workers();
        WSACleanup();
        throw;
    }
}

ProxyServer::~ProxyServer() {
    stop_workers();
    WSACleanup();
}

void ProxyServer::serve_clients() {
    while (!stopping_) {
        const SOCKET client = accept_client();
        if (client == INVALID_SOCKET) {
            return;
        }
        ClientSession session(client);
        if (!stopping_) {
            session.handle(stopping_, filter_, cache_, logger_, timeout_seconds_);
        }
    }
}

SOCKET ProxyServer::accept_client() {
    const std::lock_guard<std::mutex> guard(accept_mutex_);
    while (!stopping_) {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(listener_, &readable);
        timeval timeout{0, 100000};
        const int ready = select(0, &readable, nullptr, nullptr, &timeout);
        if (ready == SOCKET_ERROR) {
            return INVALID_SOCKET;
        }
        if (ready == 0 || stopping_) {
            continue;
        }

        const SOCKET client = accept(listener_, nullptr, nullptr);
        if (client != INVALID_SOCKET) {
            return client;
        }
    }
    return INVALID_SOCKET;
}

void ProxyServer::stop_workers() {
    stopping_ = true;
    {
        const std::lock_guard<std::mutex> guard(accept_mutex_);
        if (listener_ != INVALID_SOCKET) {
            closesocket(listener_);
            listener_ = INVALID_SOCKET;
        }
    }
    for (auto& worker : workers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
}
