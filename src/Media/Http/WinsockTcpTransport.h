#pragma once

#include "Media/Http/IHttpTransport.h"

#include <cstdint>

class WinsockTcpTransport final : public IHttpTransport {
  public:
    WinsockTcpTransport() = default;
    ~WinsockTcpTransport() override;

    WinsockTcpTransport(const WinsockTcpTransport&) = delete;
    WinsockTcpTransport& operator=(const WinsockTcpTransport&) = delete;
    WinsockTcpTransport(WinsockTcpTransport&&) = delete;
    WinsockTcpTransport& operator=(WinsockTcpTransport&&) = delete;

    HttpTransportResult connect(const std::string& host, std::uint16_t port,
                                std::chrono::milliseconds timeout) override;
    HttpTransportResult write_all(const std::uint8_t* data, std::size_t size,
                                  std::chrono::milliseconds timeout) override;
    HttpTransportResult read_some(std::uint8_t* destination, std::size_t capacity,
                                  std::chrono::milliseconds idle_timeout) override;
    void close() noexcept override;

  private:
    static constexpr std::uintptr_t invalid_socket =
        static_cast<std::uintptr_t>(~std::uintptr_t{0});

    std::uintptr_t socket_ = invalid_socket;
};
