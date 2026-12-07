#pragma once

#include "Media/Http/HttpUrl.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

// 单次请求的超时配置。
struct HttpTimeouts {
    std::chrono::milliseconds connect{3000}; // 连接等待上限。
    std::chrono::milliseconds read{5000}; // 响应头及单次读取等待上限。
    std::chrono::milliseconds total{0}; // 总期限暂不支持，非零会被拒绝。
};

// 闭区间分片请求。
struct HttpRangeRequest {
    std::string url;
    std::uint64_t first_byte = 0; // 起始字节。
    std::uint64_t last_byte = 0;
    HttpTimeouts timeouts; // 超时配置。
    std::size_t max_redirects = 3; // 跳转上限。
    std::size_t max_body_bytes = 512U * 1024U; // 正文容量上限。
};

// 分片请求错误。
enum class HttpRangeError {
    None,
    Cancelled,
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

// 已校验的分片响应。
struct HttpRangeResponse {
    std::vector<std::uint8_t> body; // 完整正文。
    std::uint64_t first_byte = 0; // 实际起点。
    std::uint64_t last_byte = 0;
    std::uint64_t total_size = 0;
    std::string effective_url; // 最终地址。
};

// 请求结果。
struct HttpRangeResult {
    HttpRangeError error = HttpRangeError::InvalidRequest; // 错误分类。
    std::error_code transport_error; // 系统错误。
    int http_status = 0; // 响应状态码。
    HttpRangeResponse response; // 成功响应。
};

// 单条响应头。
struct HttpHeaderField {
    std::string name; // 字段名。
    std::string value; // 字段值。
};

// 执行器错误。
enum class HttpBackendError {
    None,
    Cancelled,
    ConnectTimeout,
    ReadTimeout,
    TransportError,
    MalformedResponse,
    HeaderTooLarge
};

// 请求建立结果。
struct HttpBackendOpenResult {
    HttpBackendError error = HttpBackendError::TransportError; // 错误分类。
    std::error_code system_error; // 系统错误。
    int http_status = 0; // 响应状态码。
    std::vector<HttpHeaderField> headers; // 所需响应头。
};

// 正文读取结果。
struct HttpBackendReadResult {
    HttpBackendError error = HttpBackendError::TransportError;
    std::error_code system_error;
    std::size_t bytes_read = 0; // 本次字节数。
    bool eof = false; // 是否结束。
};

// 单次请求执行器，独占系统句柄。
class IHttpRangeBackend {
  public:
    virtual ~IHttpRangeBackend() = default;
    // 发起请求并读取响应头。
    virtual HttpBackendOpenResult open(const HttpUrl& url, std::uint64_t first, std::uint64_t last,
                                       const HttpTimeouts& timeouts) = 0;
    // 读取部分正文。
    virtual HttpBackendReadResult read_some(std::uint8_t* destination, std::size_t capacity) = 0;
    // 终止请求并回收句柄。
    virtual void cancel() noexcept = 0;
};

// 请求执行器工厂。
using HttpBackendFactory = std::function<std::unique_ptr<IHttpRangeBackend>()>;

// 分片请求与校验入口。
class HttpRangeClient {
  public:
    HttpRangeClient();
    explicit HttpRangeClient(HttpBackendFactory backend_factory);

    HttpRangeClient(const HttpRangeClient&) = delete;
    HttpRangeClient& operator=(const HttpRangeClient&) = delete;
    HttpRangeClient(HttpRangeClient&&) = delete;
    HttpRangeClient& operator=(HttpRangeClient&&) = delete;

    // 执行一次完整分片请求。
    HttpRangeResult get(const HttpRangeRequest& request);
    // 终止当前请求，等待回收完成；调用方须保证对象仍存活。
    // 不可从正在执行本对象请求的同一线程调用。
    void cancel() noexcept;

  private:
    HttpRangeResult get_impl(const HttpRangeRequest& request);// 内部实现。
    bool cancelled() const noexcept;        // 是否已被取消。

    HttpBackendFactory backend_factory_; // 执行器创建函数。
    mutable std::mutex state_mutex_; // 请求状态锁。
    std::condition_variable finished_; // 请求结束通知。
    std::weak_ptr<IHttpRangeBackend> active_backend_; // 活动执行器。
    bool in_use_ = false; // 请求进行中。
    bool cancelled_ = false; // 终态取消标志。
    bool cancel_dispatched_ = false; // 已发出底层取消。
    bool cancel_running_ = false; // 正在回收活动请求。
};

// 返回错误名称。
const char* http_range_error_name(HttpRangeError error) noexcept;
