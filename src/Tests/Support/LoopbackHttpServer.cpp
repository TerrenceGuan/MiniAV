#include "Tests/Support/LoopbackHttpServer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <limits>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <winsock2.h>
#include <ws2tcpip.h>

namespace miniav::test {
namespace {

constexpr std::uintptr_t invalid_socket_value = static_cast<std::uintptr_t>(~std::uintptr_t{0});

class TestWinsockRuntime {
  public:
    TestWinsockRuntime() {
        WSADATA data{};
        error_ = WSAStartup(MAKEWORD(2, 2), &data);
    }

    ~TestWinsockRuntime() {
        if (error_ == 0) {
            WSACleanup();
        }
    }

    int error() const noexcept {
        return error_;
    }

  private:
    int error_ = 0;
};

TestWinsockRuntime& test_winsock_runtime() {
    static TestWinsockRuntime runtime;
    return runtime;
}

SOCKET native_socket(std::uintptr_t value) {
    return static_cast<SOCKET>(value);
}

void close_socket(SOCKET socket) noexcept {
    if (socket != INVALID_SOCKET) {
        shutdown(socket, SD_BOTH);
        closesocket(socket);
    }
}

} // 匿名命名空间

class LoopbackHttpServer::Impl {
  public:
    Impl(LoopbackHttpHandler handler, std::size_t expected_connections, bool concurrent)
        : handler_(std::move(handler)), expected_connections_(expected_connections),
          concurrent_(concurrent) {
        start();
    }

    ~Impl() {
        stop_.store(true, std::memory_order_release);
        close_listener();
        if (worker_.joinable()) {
            worker_.join();
        }
        for (auto& client : client_workers_)
            if (client.joinable())
                client.join();
    }

    bool valid() const noexcept {
        return valid_.load(std::memory_order_acquire);
    }

    std::uint16_t port() const noexcept {
        return port_;
    }

    std::string error() const {
        std::lock_guard<std::mutex> lock(error_mutex_);
        return error_;
    }

  private:
    void set_error(const std::string& message) {
        {
            std::lock_guard<std::mutex> lock(error_mutex_);
            error_ = message;
        }
        valid_.store(false, std::memory_order_release);
    }

    void start() {
        const int runtime_error = test_winsock_runtime().error();
        if (runtime_error != 0) {
            set_error("WSAStartup failed: " + std::to_string(runtime_error));
            return;
        }
        if (!handler_ || expected_connections_ == 0) {
            set_error("invalid loopback server configuration");
            return;
        }

        const SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener == INVALID_SOCKET) {
            set_error("socket failed: " + std::to_string(WSAGetLastError()));
            return;
        }

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) ==
            SOCKET_ERROR) {
            const int error = WSAGetLastError();
            close_socket(listener);
            set_error("bind failed: " + std::to_string(error));
            return;
        }
        if (listen(listener, SOMAXCONN) == SOCKET_ERROR) {
            const int error = WSAGetLastError();
            close_socket(listener);
            set_error("listen failed: " + std::to_string(error));
            return;
        }

        int address_size = sizeof(address);
        if (getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_size) ==
            SOCKET_ERROR) {
            const int error = WSAGetLastError();
            close_socket(listener);
            set_error("getsockname failed: " + std::to_string(error));
            return;
        }

        listener_.store(static_cast<std::uintptr_t>(listener), std::memory_order_release);
        port_ = ntohs(address.sin_port);
        valid_.store(true, std::memory_order_release);
        worker_ = std::thread([this]() { run(); });
    }

    void run() {
        for (std::size_t index = 0;
             index < expected_connections_ && !stop_.load(std::memory_order_acquire); ++index) {
            const SOCKET listener = native_socket(listener_.load(std::memory_order_acquire));
            if (listener == INVALID_SOCKET) {
                break;
            }

            const SOCKET client = accept(listener, nullptr, nullptr);
            if (client == INVALID_SOCKET) {
                if (!stop_.load(std::memory_order_acquire)) {
                    set_error("accept failed: " + std::to_string(WSAGetLastError()));
                }
                break;
            }

            if (concurrent_) {
                client_workers_.emplace_back([this, client, index] { handle(client, index); });
            } else {
                handle(client, index);
            }
        }
        close_listener();
    }

    void handle(SOCKET client, std::size_t index) {

            // 禁用发送合并，确保分段响应的间隔可控。
            const int no_delay = 1;
            if (setsockopt(client, IPPROTO_TCP, TCP_NODELAY,
                           reinterpret_cast<const char*>(&no_delay),
                           sizeof(no_delay)) == SOCKET_ERROR) {
                const int error = WSAGetLastError();
                close_socket(client);
                set_error("TCP_NODELAY failed: " + std::to_string(error));
                return;
            }

            std::string request;
            std::array<char, 4096> buffer{};
            while (request.find("\r\n\r\n") == std::string::npos && request.size() <= 64U * 1024U) {
                const int received =
                    recv(client, buffer.data(), static_cast<int>(buffer.size()), 0);
                if (received <= 0) {
                    break;
                }
                request.append(buffer.data(), static_cast<std::size_t>(received));
            }

            if (request.find("\r\n\r\n") == std::string::npos) {
                close_socket(client);
                set_error("client request was incomplete");
                return;
            }

            const LoopbackHttpReply reply = handler_(request, index);
            bool send_failed = false;
            for (const LoopbackHttpChunk& chunk : reply.chunks) {
                if (chunk.before_send)
                    chunk.before_send();
                if (chunk.delay_before.count() > 0) {
                    std::this_thread::sleep_for(chunk.delay_before);
                }

                std::size_t sent_total = 0;
                while (sent_total < chunk.bytes.size()) {
                    const std::size_t remaining = chunk.bytes.size() - sent_total;
                    const int amount = send(
                        client, chunk.bytes.data() + sent_total,
                        static_cast<int>(std::min<std::size_t>(
                            remaining, static_cast<std::size_t>(std::numeric_limits<int>::max()))),
                        0);
                    if (amount <= 0) {
                        send_failed = true;
                        break;
                    }
                    sent_total += static_cast<std::size_t>(amount);
                }
                if (send_failed) {
                    break;
                }
            }
            if (reply.reset_after_send) {
                linger reset{1, 0};
                setsockopt(client, SOL_SOCKET, SO_LINGER,
                           reinterpret_cast<const char*>(&reset), sizeof(reset));
                closesocket(client);
            } else {
                close_socket(client);
            }
            if (reply.after_send)
                reply.after_send();
    }

    void close_listener() noexcept {
        const std::uintptr_t previous =
            listener_.exchange(invalid_socket_value, std::memory_order_acq_rel);
        if (previous != invalid_socket_value) {
            close_socket(native_socket(previous));
        }
    }

    LoopbackHttpHandler handler_;
    std::size_t expected_connections_ = 0;
    bool concurrent_ = false;
    std::atomic<std::uintptr_t> listener_{invalid_socket_value};
    std::atomic<bool> stop_{false};
    std::atomic<bool> valid_{false};
    std::uint16_t port_ = 0;
    mutable std::mutex error_mutex_;
    std::string error_;
    std::thread worker_;
    std::vector<std::thread> client_workers_;
};

LoopbackHttpServer::LoopbackHttpServer(LoopbackHttpHandler handler,
                                       std::size_t expected_connections, bool concurrent)
    : impl_(std::make_unique<Impl>(std::move(handler), expected_connections, concurrent)) {}

LoopbackHttpServer::~LoopbackHttpServer() = default;

bool LoopbackHttpServer::valid() const noexcept {
    return impl_->valid();
}

std::uint16_t LoopbackHttpServer::port() const noexcept {
    return impl_->port();
}

std::string LoopbackHttpServer::error() const {
    return impl_->error();
}

} // 测试命名空间
