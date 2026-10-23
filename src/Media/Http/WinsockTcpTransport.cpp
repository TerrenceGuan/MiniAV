#include "Media/Http/WinsockTcpTransport.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <memory>
#include <string>
#include <vector>
#include <winsock2.h>
#include <ws2tcpip.h>

#if defined(__MINGW32__)
// Some MinGW ws2tcpip.h releases omit these Windows 8+ declarations even
// though their import library exports both functions.
extern "C" WINSOCK_API_LINKAGE INT WSAAPI GetAddrInfoExCancel(LPHANDLE handle);
extern "C" WINSOCK_API_LINKAGE INT WSAAPI GetAddrInfoExOverlappedResult(LPOVERLAPPED overlapped);
#endif

namespace {

class WinsockRuntime {
  public:
    WinsockRuntime() {
        WSADATA data{};
        error_ = WSAStartup(MAKEWORD(2, 2), &data);
    }

    ~WinsockRuntime() {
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

WinsockRuntime& winsock_runtime() {
    static WinsockRuntime runtime;
    return runtime;
}

std::error_code socket_error(int value) {
    return std::error_code(value, std::system_category());
}

HttpTransportResult transport_error(int value) {
    return {HttpTransportStatus::Error, 0, socket_error(value)};
}

HttpTransportResult transport_timeout(std::size_t transferred = 0) {
    return {HttpTransportStatus::Timeout, transferred, {}};
}

std::chrono::milliseconds remaining_time(std::chrono::steady_clock::time_point deadline) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
        return std::chrono::milliseconds{0};
    }
    const auto remaining = deadline - now;
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
    return milliseconds.count() == 0 ? std::chrono::milliseconds{1} : milliseconds;
}

timeval make_timeval(std::chrono::milliseconds timeout) {
    const auto total_milliseconds = timeout.count();
    const auto max_seconds = static_cast<long long>(std::numeric_limits<long>::max());
    const auto seconds = std::min(total_milliseconds / 1000, max_seconds);

    timeval value{};
    value.tv_sec = static_cast<long>(seconds);
    value.tv_usec =
        seconds == max_seconds ? 0 : static_cast<long>((total_milliseconds % 1000) * 1000);
    return value;
}

int wait_for_socket(SOCKET socket, bool read, bool write, std::chrono::milliseconds timeout) {
    fd_set read_set;
    fd_set write_set;
    fd_set error_set;
    FD_ZERO(&read_set);
    FD_ZERO(&write_set);
    FD_ZERO(&error_set);

    if (read) {
        FD_SET(socket, &read_set);
    }
    if (write) {
        FD_SET(socket, &write_set);
    }
    FD_SET(socket, &error_set);

    timeval value = make_timeval(timeout);
    return select(0, read ? &read_set : nullptr, write ? &write_set : nullptr, &error_set, &value);
}

SOCKET native_socket(std::uintptr_t value) {
    return static_cast<SOCKET>(value);
}

void close_native_socket(SOCKET socket) noexcept {
    if (socket != INVALID_SOCKET) {
        shutdown(socket, SD_BOTH);
        closesocket(socket);
    }
}

struct AddressListDeleter {
    void operator()(ADDRINFOEXW* addresses) const noexcept {
        if (addresses != nullptr) {
            FreeAddrInfoExW(addresses);
        }
    }
};

using AddressList = std::unique_ptr<ADDRINFOEXW, AddressListDeleter>;

HttpTransportResult resolve_addresses(const std::string& host, std::uint16_t port,
                                      std::chrono::steady_clock::time_point deadline,
                                      AddressList& addresses) {
    const WSAEVENT event = WSACreateEvent();
    if (event == WSA_INVALID_EVENT) {
        return transport_error(WSAGetLastError());
    }
    struct EventGuard {
        WSAEVENT event;
        ~EventGuard() {
            WSACloseEvent(event);
        }
    } event_guard{event};

    OVERLAPPED overlapped{};
    overlapped.hEvent = event;
    HANDLE lookup_handle = nullptr;
    ADDRINFOEXW hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    const std::wstring wide_host(host.begin(), host.end());
    const std::wstring service = std::to_wstring(port);
    ADDRINFOEXW* raw_addresses = nullptr;

    // A non-null OVERLAPPED is required for cancellable resolution. The
    // transport stays synchronous: only this calling thread waits on an event.
    int result = GetAddrInfoExW(wide_host.c_str(), service.c_str(), NS_DNS, nullptr, &hints,
                                &raw_addresses, nullptr, &overlapped, nullptr, &lookup_handle);
    bool timed_out = false;
    std::error_code wait_error;
    if (result == WSA_IO_PENDING) {
        const auto remaining = remaining_time(deadline);
        const DWORD wait_ms = static_cast<DWORD>(
            std::min<long long>(remaining.count(), static_cast<long long>(WSA_INFINITE) - 1));
        const DWORD wait_result = WSAWaitForMultipleEvents(1, &event, TRUE, wait_ms, FALSE);
        timed_out = wait_result == WSA_WAIT_TIMEOUT;
        if (wait_result == WSA_WAIT_FAILED) {
            wait_error = socket_error(WSAGetLastError());
        }
        if (timed_out || wait_error) {
            // Cancellation immediately completes the caller's event. Reap that
            // completion before the stack-owned OVERLAPPED/result are released.
            // Windows may retain a legacy provider's own internal work.
            GetAddrInfoExCancel(&lookup_handle);
            WSAWaitForMultipleEvents(1, &event, TRUE, WSA_INFINITE, FALSE);
        }
        result = GetAddrInfoExOverlappedResult(&overlapped);
    }

    addresses.reset(raw_addresses);
    if (wait_error) {
        return {HttpTransportStatus::Error, 0, wait_error};
    }
    if (timed_out || remaining_time(deadline).count() <= 0 || result == WSAETIMEDOUT) {
        return transport_timeout();
    }
    if (result != 0) {
        return transport_error(result);
    }
    return {HttpTransportStatus::Success, 0, {}};
}

} // namespace

WinsockTcpTransport::~WinsockTcpTransport() {
    close();
}

HttpTransportResult WinsockTcpTransport::connect(const std::string& host, std::uint16_t port,
                                                 std::chrono::milliseconds timeout) {
    close();
    if (host.empty()) {
        return {HttpTransportStatus::Error, 0, std::make_error_code(std::errc::invalid_argument)};
    }
    if (timeout.count() <= 0) {
        return transport_timeout();
    }

    const int runtime_error = winsock_runtime().error();
    if (runtime_error != 0) {
        return transport_error(runtime_error);
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    AddressList addresses;
    const auto resolution = resolve_addresses(host, port, deadline, addresses);
    if (resolution.status != HttpTransportStatus::Success) {
        return resolution;
    }

    std::vector<ADDRINFOEXW*> candidates;
    for (auto* address = addresses.get(); address != nullptr; address = address->ai_next) {
        candidates.push_back(address);
    }
    // Prefer IPv4 when both families are returned (including localhost). IPv6
    // literals still select their sole IPv6 candidate.
    std::stable_sort(candidates.begin(), candidates.end(), [](const auto* left, const auto* right) {
        return left->ai_family == AF_INET && right->ai_family != AF_INET;
    });
    std::error_code last_error = std::make_error_code(std::errc::host_unreachable);
    for (const auto* address : candidates) {
        const auto remaining = remaining_time(deadline);
        if (remaining.count() <= 0) {
            return transport_timeout();
        }

        const SOCKET candidate =
            socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (candidate == INVALID_SOCKET) {
            last_error = socket_error(WSAGetLastError());
            continue;
        }

        u_long non_blocking = 1;
        if (ioctlsocket(candidate, FIONBIO, &non_blocking) != 0) {
            last_error = socket_error(WSAGetLastError());
            close_native_socket(candidate);
            continue;
        }

        bool connected = false;
        const int connect_result =
            ::connect(candidate, address->ai_addr, static_cast<int>(address->ai_addrlen));
        if (connect_result == 0) {
            connected = true;
        } else {
            const int error = WSAGetLastError();
            if (error == WSAEWOULDBLOCK || error == WSAEINPROGRESS) {
                const int wait_result =
                    wait_for_socket(candidate, false, true, remaining_time(deadline));
                if (wait_result == 0) {
                    close_native_socket(candidate);
                    return transport_timeout();
                }
                if (wait_result == SOCKET_ERROR) {
                    last_error = socket_error(WSAGetLastError());
                } else {
                    int socket_status = 0;
                    int status_size = sizeof(socket_status);
                    if (getsockopt(candidate, SOL_SOCKET, SO_ERROR,
                                   reinterpret_cast<char*>(&socket_status), &status_size) == 0 &&
                        socket_status == 0) {
                        connected = true;
                    } else {
                        last_error =
                            socket_error(socket_status == 0 ? WSAGetLastError() : socket_status);
                    }
                }
            } else {
                last_error = socket_error(error);
            }
        }

        if (connected) {
            if (remaining_time(deadline).count() <= 0) {
                close_native_socket(candidate);
                return transport_timeout();
            }
            // Keep it nonblocking so a send/recv after select cannot overrun
            // its deadline by entering another blocking system call.
            socket_ = static_cast<std::uintptr_t>(candidate);
            return {HttpTransportStatus::Success, 0, {}};
        }
        close_native_socket(candidate);
    }

    return {HttpTransportStatus::Error, 0, last_error};
}

HttpTransportResult WinsockTcpTransport::write_all(const std::uint8_t* data, std::size_t size,
                                                   std::chrono::milliseconds timeout) {
    if (socket_ == invalid_socket) {
        return {HttpTransportStatus::Error, 0, std::make_error_code(std::errc::not_connected)};
    }
    if (size != 0 && data == nullptr) {
        return {HttpTransportStatus::Error, 0, std::make_error_code(std::errc::invalid_argument)};
    }
    if (timeout.count() <= 0) {
        return transport_timeout();
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::size_t total = 0;
    while (total < size) {
        const auto remaining = remaining_time(deadline);
        if (remaining.count() <= 0) {
            return transport_timeout(total);
        }
        const int wait_result = wait_for_socket(native_socket(socket_), false, true, remaining);
        if (wait_result == 0) {
            return transport_timeout(total);
        }
        if (wait_result == SOCKET_ERROR) {
            return {HttpTransportStatus::Error, total, socket_error(WSAGetLastError())};
        }

        const std::size_t chunk = std::min<std::size_t>(
            size - total, static_cast<std::size_t>(std::numeric_limits<int>::max()));
        const int sent = send(native_socket(socket_), reinterpret_cast<const char*>(data + total),
                              static_cast<int>(chunk), 0);
        if (sent == SOCKET_ERROR) {
            const int error = WSAGetLastError();
            if (error == WSAEWOULDBLOCK) {
                continue;
            }
            return {HttpTransportStatus::Error, total, socket_error(error)};
        }
        if (sent == 0) {
            return {HttpTransportStatus::Error, total,
                    std::make_error_code(std::errc::connection_reset)};
        }
        total += static_cast<std::size_t>(sent);
    }
    return {HttpTransportStatus::Success, total, {}};
}

HttpTransportResult WinsockTcpTransport::read_some(std::uint8_t* destination, std::size_t capacity,
                                                   std::chrono::milliseconds idle_timeout) {
    if (socket_ == invalid_socket) {
        return {HttpTransportStatus::Error, 0, std::make_error_code(std::errc::not_connected)};
    }
    if (destination == nullptr || capacity == 0) {
        return {HttpTransportStatus::Error, 0, std::make_error_code(std::errc::invalid_argument)};
    }
    if (idle_timeout.count() <= 0) {
        return transport_timeout();
    }

    const auto deadline = std::chrono::steady_clock::now() + idle_timeout;
    while (true) {
        const auto remaining = remaining_time(deadline);
        if (remaining.count() <= 0) {
            return transport_timeout();
        }
        const int wait_result = wait_for_socket(native_socket(socket_), true, false, remaining);
        if (wait_result == 0) {
            return transport_timeout();
        }
        if (wait_result == SOCKET_ERROR) {
            return transport_error(WSAGetLastError());
        }

        const std::size_t chunk = std::min<std::size_t>(
            capacity, static_cast<std::size_t>(std::numeric_limits<int>::max()));
        const int received = recv(native_socket(socket_), reinterpret_cast<char*>(destination),
                                  static_cast<int>(chunk), 0);
        if (received > 0) {
            return {HttpTransportStatus::Success, static_cast<std::size_t>(received), {}};
        }
        if (received == 0) {
            return {HttpTransportStatus::Eof, 0, {}};
        }

        const int error = WSAGetLastError();
        if (error != WSAEWOULDBLOCK) {
            return transport_error(error);
        }
    }
}

void WinsockTcpTransport::close() noexcept {
    if (socket_ == invalid_socket) {
        return;
    }
    close_native_socket(native_socket(socket_));
    socket_ = invalid_socket;
}
