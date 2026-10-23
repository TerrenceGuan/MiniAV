#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <system_error>

enum class HttpTransportStatus { Success, Eof, Timeout, Error };

struct HttpTransportResult {
    HttpTransportStatus status = HttpTransportStatus::Error;
    std::size_t bytes_transferred = 0;
    std::error_code error;
};

class IHttpTransport {
  public:
    virtual ~IHttpTransport() = default;

    virtual HttpTransportResult connect(const std::string& host, std::uint16_t port,
                                        std::chrono::milliseconds timeout) = 0;
    virtual HttpTransportResult write_all(const std::uint8_t* data, std::size_t size,
                                          std::chrono::milliseconds timeout) = 0;
    virtual HttpTransportResult read_some(std::uint8_t* destination, std::size_t capacity,
                                          std::chrono::milliseconds idle_timeout) = 0;
    virtual void close() noexcept = 0;
};
