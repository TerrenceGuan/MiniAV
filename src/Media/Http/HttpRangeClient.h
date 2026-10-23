#pragma once

#include "Media/Http/IHttpTransport.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

struct HttpTimeouts {
    std::chrono::milliseconds connect{3000};
    std::chrono::milliseconds read{5000};

    // Zero disables the whole-transaction deadline. A positive value covers
    // every redirect, connect, send and receive in the transaction.
    std::chrono::milliseconds total{0};
};

struct HttpRangeRequest {
    std::string url;
    std::uint64_t first_byte = 0;
    std::uint64_t last_byte = 0;
    HttpTimeouts timeouts;
    std::size_t max_redirects = 3; // Callers may lower, but never raise, the limit of three.
};

enum class HttpRangeError {
    None,
    InvalidRequest,
    InvalidUrl,
    UnsupportedScheme,
    ConcurrentRequestNotAllowed,
    TransportError,
    ConnectTimeout,
    ReadTimeout,
    TotalTimeout,
    MalformedResponse,
    HeaderTooLarge,
    MissingRequiredHeader,
    ConflictingHeader,
    UnsupportedTransferEncoding,
    RangeNotSupported,
    RangeNotSatisfiable,
    Forbidden,
    NotFound,
    UnexpectedHttpStatus,
    RedirectError,
    RedirectLimitExceeded,
    RedirectLoop,
    ContentRangeMismatch,
    ContentLengthMismatch,
    ShortBody,
    ResponseBodyTooLarge
};

struct HttpRangeResponse {
    std::vector<std::uint8_t> body;
    std::uint64_t first_byte = 0;
    std::uint64_t last_byte = 0;
    std::uint64_t total_size = 0;
    std::string effective_url;
};

struct HttpRangeResult {
    HttpRangeError error = HttpRangeError::InvalidRequest;
    std::error_code transport_error;
    int http_status = 0;
    HttpRangeResponse response;
};

using HttpTransportFactory = std::function<std::unique_ptr<IHttpTransport>()>;

class HttpRangeClient {
  public:
    HttpRangeClient();
    explicit HttpRangeClient(HttpTransportFactory transport_factory);

    HttpRangeClient(const HttpRangeClient&) = delete;
    HttpRangeClient& operator=(const HttpRangeClient&) = delete;
    HttpRangeClient(HttpRangeClient&&) = delete;
    HttpRangeClient& operator=(HttpRangeClient&&) = delete;

    HttpRangeResult get(const HttpRangeRequest& request);

  private:
    HttpTransportFactory transport_factory_;
    std::atomic_flag in_use_ = ATOMIC_FLAG_INIT;
};

const char* http_range_error_name(HttpRangeError error) noexcept;
