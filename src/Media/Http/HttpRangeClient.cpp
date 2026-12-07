#include "Media/Http/HttpRangeClient.h"

#include "Media/Http/WinHttpRangeBackend.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <limits>
#include <new>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace {

constexpr std::size_t redirect_hard_limit = 3; // 最多跳转次数。
constexpr std::size_t body_hard_limit = 8U * 1024U * 1024U; // 正文绝对上限。
constexpr std::size_t read_chunk_size = 16U * 1024U; // 单次读取大小。

// 构造失败结果。
HttpRangeResult failure(HttpRangeError error, int status = 0, std::error_code system_error = {}) {
    HttpRangeResult result;
    result.error = error;
    result.http_status = status;
    result.transport_error = system_error;
    return result;
}

// 映射执行器错误。
HttpRangeError map_backend_error(HttpBackendError error) {
    switch (error) {
    case HttpBackendError::None:
        return HttpRangeError::None;
    case HttpBackendError::Cancelled:
        return HttpRangeError::Cancelled;
    case HttpBackendError::ConnectTimeout:
        return HttpRangeError::ConnectTimeout;
    case HttpBackendError::ReadTimeout:
        return HttpRangeError::ReadTimeout;
    case HttpBackendError::TransportError:
        return HttpRangeError::TransportError;
    case HttpBackendError::MalformedResponse:
        return HttpRangeError::MalformedResponse;
    case HttpBackendError::HeaderTooLarge:
        return HttpRangeError::HeaderTooLarge;
    }
    return HttpRangeError::TransportError;
}

// 映射地址错误。
HttpRangeError map_url_error(HttpUrlError error) {
    return error == HttpUrlError::UnsupportedScheme ? HttpRangeError::UnsupportedScheme
                                                    : HttpRangeError::InvalidUrl;
}

// 比较不区分大小写的文本。
bool equal_ascii_ignore_case(std::string_view lhs, std::string_view rhs) {
    if (lhs.size() != rhs.size())
        return false;
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        const auto lower = [](unsigned char c) {
            return static_cast<unsigned char>(std::tolower(c));
        };
        if (lower(static_cast<unsigned char>(lhs[i])) != lower(static_cast<unsigned char>(rhs[i])))
            return false;
    }
    return true;
}

// 去除首尾空白。
std::string_view trim_ows(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
        text.remove_suffix(1);
    }
    return text;
}

// 响应头查找状态。
enum class LookupStatus { Missing, Found, Conflict };
// 响应头查找结果。
struct HeaderLookup {
    LookupStatus status = LookupStatus::Missing;
    std::string value;
};

// 查找并核对重复响应头。
HeaderLookup lookup_header(const std::vector<HttpHeaderField>& headers, std::string_view name) {
    HeaderLookup found;
    for (const auto& header : headers) {
        if (!equal_ascii_ignore_case(header.name, name))
            continue;
        const std::string value(trim_ows(header.value));
        if (found.status == LookupStatus::Missing) {
            found.status = LookupStatus::Found;
            found.value = value;
        } else if (found.value != value) {
            return {LookupStatus::Conflict, {}};
        }
    }
    return found;
}

// 解析无符号整数。
bool parse_unsigned(std::string_view text, std::uint64_t& result) {
    if (text.empty())
        return false;
    std::uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9')
            return false;
        const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
        if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    result = value;
    return true;
}

// 资源字节范围。
struct ContentRange {
    std::uint64_t first = 0;
    std::uint64_t last = 0;
    std::uint64_t total = 0;
};

// 解析响应字节范围。
bool parse_content_range(std::string_view text, ContentRange& result) {
    text = trim_ows(text);
    if (text.size() < 7 || !equal_ascii_ignore_case(text.substr(0, 6), "bytes "))
        return false;
    text.remove_prefix(6);
    const auto dash = text.find('-');
    const auto slash = text.find('/');
    if (dash == std::string_view::npos || slash == std::string_view::npos || dash == 0 ||
        slash <= dash + 1 || slash + 1 >= text.size() ||
        text.find('-', dash + 1) != std::string_view::npos ||
        text.find('/', slash + 1) != std::string_view::npos)
        return false;
    ContentRange parsed;
    if (!parse_unsigned(text.substr(0, dash), parsed.first) ||
        !parse_unsigned(text.substr(dash + 1, slash - dash - 1), parsed.last) ||
        !parse_unsigned(text.substr(slash + 1), parsed.total) || parsed.first > parsed.last ||
        parsed.last >= parsed.total)
        return false;
    result = parsed;
    return true;
}

// 判断是否为支持的跳转状态。
bool is_redirect(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

} // 匿名命名空间

HttpRangeClient::HttpRangeClient() : HttpRangeClient(make_winhttp_range_backend) {}

HttpRangeClient::HttpRangeClient(HttpBackendFactory backend_factory)
    : backend_factory_(std::move(backend_factory)) {}

HttpRangeResult HttpRangeClient::get(const HttpRangeRequest& request) {
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (cancelled_)
            return failure(HttpRangeError::Cancelled);
        if (in_use_)
            return failure(HttpRangeError::ConcurrentRequestNotAllowed);
        in_use_ = true;
    }

    HttpRangeResult result;
    try {
        result = get_impl(request);
    } catch (const std::bad_alloc&) {
        result = failure(HttpRangeError::ResponseBodyTooLarge);
    } catch (...) {
        result = failure(HttpRangeError::TransportError);
    }
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        // 所有结果共用发布点，异常路径也服从取消裁决。
        if (cancelled_)
            result = failure(HttpRangeError::Cancelled);
        active_backend_.reset();
        in_use_ = false;
    }
    finished_.notify_all();
    return result;
}

void HttpRangeClient::cancel() noexcept {
    std::shared_ptr<IHttpRangeBackend> backend;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        cancelled_ = true;
        if (!cancel_dispatched_) {
            cancel_dispatched_ = true;
            backend = active_backend_.lock();//弱引用提升强引用
            cancel_running_ = static_cast<bool>(backend);
        }
    }
    //释放锁之后再调用backend->cancel()
    if (backend) {
        backend->cancel();
        backend.reset();
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            cancel_running_ = false;
        }
        finished_.notify_all();
    }
    std::unique_lock<std::mutex> lock(state_mutex_);
    finished_.wait(lock, [this] { return !in_use_ && !cancel_running_; });
}

bool HttpRangeClient::cancelled() const noexcept {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return cancelled_;
}

HttpRangeResult HttpRangeClient::get_impl(const HttpRangeRequest& request) {
    if (!backend_factory_ || request.first_byte > request.last_byte ||
        request.max_body_bytes == 0 || request.max_body_bytes > body_hard_limit ||
        request.timeouts.connect.count() <= 0 || request.timeouts.read.count() <= 0 ||
        request.timeouts.connect.count() > INT_MAX || request.timeouts.read.count() > INT_MAX ||
        request.timeouts.total.count() != 0) {
        return failure(HttpRangeError::InvalidRequest);
    }

    const std::uint64_t difference = request.last_byte - request.first_byte;
    if (difference >= request.max_body_bytes) {
        return failure(HttpRangeError::ResponseBodyTooLarge);
    }
    const std::uint64_t requested_size = difference + 1;    //请求总字节数

    //初始化环境
    //把字符串 URL 拆成「主机名 + 端口 + 路径」的结构化对象，解析失败直接返回对应错误。
    HttpUrl url;
    const auto url_error = HttpUrl::parse(request.url, url);//引用传参
    if (url_error != HttpUrlError::None)
        return failure(map_url_error(url_error));
    //重定向防护
    std::unordered_set<std::string> visited;//检测重定向死循环
    visited.insert(url.canonical());
    std::size_t redirects = 0;

    while (true) {
        if (cancelled())
            return failure(HttpRangeError::Cancelled);
        std::shared_ptr<IHttpRangeBackend> backend(backend_factory_());
        if (!backend)
            return failure(HttpRangeError::TransportError);
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            active_backend_ = backend;
            if (cancelled_)
                return failure(HttpRangeError::Cancelled);
        }

        const auto opened =
            backend->open(url, request.first_byte, request.last_byte, request.timeouts);
        if (opened.error != HttpBackendError::None) {
            return failure(map_backend_error(opened.error), opened.http_status,
                           opened.system_error);
        }
        //重定向处理
        const int status = opened.http_status;
        if (is_redirect(status)) {
            const auto location = lookup_header(opened.headers, "Location");
            if (location.status == LookupStatus::Conflict) {
                return failure(HttpRangeError::ConflictingHeader, status);
            }
            if (location.status == LookupStatus::Missing || location.value.empty()) {
                return failure(HttpRangeError::RedirectError, status);
            }

            if (redirects >= std::min(request.max_redirects, redirect_hard_limit)) {
                return failure(HttpRangeError::RedirectLimitExceeded, status);
            }

            HttpUrl next;
            const auto redirect_error = HttpUrl::resolve(url, location.value, next);
            if (redirect_error != HttpUrlError::None) {
                return failure(map_url_error(redirect_error), status);
            }

            if (!visited.insert(next.canonical()).second) {
                return failure(HttpRangeError::RedirectLoop, status);
            }
            url = std::move(next);
            ++redirects;
            continue;
        }
        //最终状态码校验
        switch (status) {
        case 200:
            return failure(HttpRangeError::RangeNotSupported, status);
        case 403:
            return failure(HttpRangeError::Forbidden, status);
        case 404:
            return failure(HttpRangeError::NotFound, status);
        case 416:
            return failure(HttpRangeError::RangeNotSatisfiable, status);
        case 206:
            break;
        default:
            return failure(HttpRangeError::UnexpectedHttpStatus, status);
        }
        //响应头合法性多层校验
        const auto transfer = lookup_header(opened.headers, "Transfer-Encoding");
        if (transfer.status == LookupStatus::Conflict) {
            return failure(HttpRangeError::ConflictingHeader, status);
        }
        if (transfer.status != LookupStatus::Missing) {
            return failure(HttpRangeError::UnsupportedTransferEncoding, status);
        }
        const auto encoding = lookup_header(opened.headers, "Content-Encoding");
        if (encoding.status == LookupStatus::Conflict) {
            return failure(HttpRangeError::ConflictingHeader, status);
        }
        if (encoding.status == LookupStatus::Found &&
            !equal_ascii_ignore_case(encoding.value, "identity")) {
            return failure(HttpRangeError::UnsupportedContentEncoding, status);
        }

        const auto range_header = lookup_header(opened.headers, "Content-Range");
        const auto length_header = lookup_header(opened.headers, "Content-Length");
        if (range_header.status == LookupStatus::Conflict ||
            length_header.status == LookupStatus::Conflict) {
            return failure(HttpRangeError::ConflictingHeader, status);
        }
        if (range_header.status == LookupStatus::Missing ||
            length_header.status == LookupStatus::Missing) {
            return failure(HttpRangeError::MissingRequiredHeader, status);
        }

        ContentRange range;
        std::uint64_t length = 0;
        if (!parse_content_range(range_header.value, range) || range.first != request.first_byte ||
            range.last > request.last_byte ||
            (range.last < request.last_byte && range.last + 1 != range.total)) {
            return failure(HttpRangeError::ContentRangeMismatch, status);
        }
        if (!parse_unsigned(length_header.value, length) ||
            length != range.last - range.first + 1) {
            return failure(HttpRangeError::ContentLengthMismatch, status);
        }
        if (length > requested_size || length > request.max_body_bytes) {
            return failure(HttpRangeError::ResponseBodyTooLarge, status);
        }
        //循环接收响应体
        std::vector<std::uint8_t> body;
        try {
            body.resize(static_cast<std::size_t>(length));
        } catch (const std::bad_alloc&) {
            return failure(HttpRangeError::ResponseBodyTooLarge, status);
        }
        std::size_t received = 0;
        while (received < body.size()) {
            const std::size_t remaining = body.size() - received;
            const auto read =
                backend->read_some(body.data() + received, std::min(remaining, read_chunk_size));
            if (read.error != HttpBackendError::None) {
                return failure(map_backend_error(read.error), status, read.system_error);
            }
            if (read.eof || read.bytes_read == 0) {
                return failure(HttpRangeError::ShortBody, status, read.system_error);
            }
            if (read.bytes_read > remaining || read.bytes_read > read_chunk_size) {
                return failure(HttpRangeError::ResponseBodyTooLarge, status);
            }
            received += read.bytes_read;
        }

        HttpRangeResult result;
        result.error = HttpRangeError::None;
        result.http_status = status;
        result.response.body = std::move(body);
        result.response.first_byte = range.first;
        result.response.last_byte = range.last;
        result.response.total_size = range.total;
        result.response.effective_url = url.canonical();
        return result;
    }
}

const char* http_range_error_name(HttpRangeError error) noexcept {
    switch (error) {
    case HttpRangeError::None:
        return "none";
    case HttpRangeError::Cancelled:
        return "cancelled";
    case HttpRangeError::InvalidRequest:
        return "invalid request";
    case HttpRangeError::InvalidUrl:
        return "invalid URL";
    case HttpRangeError::UnsupportedScheme:
        return "unsupported scheme";
    case HttpRangeError::ConcurrentRequestNotAllowed:
        return "concurrent request not allowed";
    case HttpRangeError::TransportError:
        return "transport error";
    case HttpRangeError::ConnectTimeout:
        return "connect timeout";
    case HttpRangeError::ReadTimeout:
        return "read timeout";
    case HttpRangeError::MalformedResponse:
        return "malformed response";
    case HttpRangeError::HeaderTooLarge:
        return "header too large";
    case HttpRangeError::MissingRequiredHeader:
        return "missing required header";
    case HttpRangeError::ConflictingHeader:
        return "conflicting header";
    case HttpRangeError::UnsupportedTransferEncoding:
        return "unsupported transfer encoding";
    case HttpRangeError::UnsupportedContentEncoding:
        return "unsupported content encoding";
    case HttpRangeError::RangeNotSupported:
        return "range not supported";
    case HttpRangeError::RangeNotSatisfiable:
        return "range not satisfiable";
    case HttpRangeError::Forbidden:
        return "forbidden";
    case HttpRangeError::NotFound:
        return "not found";
    case HttpRangeError::UnexpectedHttpStatus:
        return "unexpected HTTP status";
    case HttpRangeError::RedirectError:
        return "redirect error";
    case HttpRangeError::RedirectLimitExceeded:
        return "redirect limit exceeded";
    case HttpRangeError::RedirectLoop:
        return "redirect loop";
    case HttpRangeError::ContentRangeMismatch:
        return "content range mismatch";
    case HttpRangeError::ContentLengthMismatch:
        return "content length mismatch";
    case HttpRangeError::ShortBody:
        return "short body";
    case HttpRangeError::ResponseBodyTooLarge:
        return "response body too large";
    }
    return "unknown";
}
