#pragma once

#include "Media/Http/HttpUrl.h"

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
    // Bounds complete response headers after REQUEST_SENT, then each body
    // data-availability/read wait. It is not a whole-transaction deadline.
    std::chrono::milliseconds read{5000};
    // A hard transaction deadline is not available until the cancellable
    // request lifecycle is implemented in stage 03. Nonzero is rejected.
    std::chrono::milliseconds total{0};
};

struct HttpRangeRequest {
    std::string url;
    std::uint64_t first_byte = 0;
    std::uint64_t last_byte = 0;
    HttpTimeouts timeouts;
    std::size_t max_redirects = 3;
    std::size_t max_body_bytes = 512U * 1024U;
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
    MalformedResponse,
    HeaderTooLarge,
    MissingRequiredHeader,
    ConflictingHeader,
    UnsupportedTransferEncoding,
    UnsupportedContentEncoding,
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

struct HttpHeaderField {
    std::string name;
    std::string value;
};

enum class HttpBackendError {
    None,
    ConnectTimeout,
    ReadTimeout,
    TransportError,
    MalformedResponse,
    HeaderTooLarge
};

struct HttpBackendOpenResult {
    HttpBackendError error = HttpBackendError::TransportError;
    std::error_code system_error;
    int http_status = 0;
    std::vector<HttpHeaderField> headers;
};

struct HttpBackendReadResult {
    HttpBackendError error = HttpBackendError::TransportError;
    std::error_code system_error;
    std::size_t bytes_read = 0;
    bool eof = false;
};

// One backend instance owns exactly one request and its platform handles.
class IHttpRangeBackend {
  public:
    virtual ~IHttpRangeBackend() = default;
    virtual HttpBackendOpenResult open(const HttpUrl& url, std::uint64_t first, std::uint64_t last,
                                       const HttpTimeouts& timeouts) = 0;
    virtual HttpBackendReadResult read_some(std::uint8_t* destination, std::size_t capacity) = 0;
};

using HttpBackendFactory = std::function<std::unique_ptr<IHttpRangeBackend>()>;

class HttpRangeClient {
  public:
    HttpRangeClient();
    explicit HttpRangeClient(HttpBackendFactory backend_factory);

    HttpRangeClient(const HttpRangeClient&) = delete;
    HttpRangeClient& operator=(const HttpRangeClient&) = delete;
    HttpRangeClient(HttpRangeClient&&) = delete;
    HttpRangeClient& operator=(HttpRangeClient&&) = delete;

    HttpRangeResult get(const HttpRangeRequest& request);

  private:
    HttpBackendFactory backend_factory_;
    std::atomic_flag in_use_ = ATOMIC_FLAG_INIT;
};

const char* http_range_error_name(HttpRangeError error) noexcept;
