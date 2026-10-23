#include "Media/Http/HttpRangeClient.h"

#include "Media/Http/HttpResponseParser.h"
#include "Media/Http/HttpUrl.h"
#include "Media/Http/WinsockTcpTransport.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <new>
#include <optional>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace {

constexpr std::size_t max_header_bytes = 32U * 1024U;
constexpr std::size_t receive_buffer_bytes = 16U * 1024U;
constexpr std::size_t redirect_hard_limit = 3;

class AtomicFlagGuard {
  public:
    explicit AtomicFlagGuard(std::atomic_flag& flag) : flag_(flag) {}
    ~AtomicFlagGuard() {
        flag_.clear(std::memory_order_release);
    }

  private:
    std::atomic_flag& flag_;
};

class TransportCloseGuard {
  public:
    explicit TransportCloseGuard(IHttpTransport& transport) : transport_(transport) {}

    ~TransportCloseGuard() {
        transport_.close();
    }

  private:
    IHttpTransport& transport_;
};

HttpRangeResult failure(HttpRangeError error, int http_status = 0,
                        std::error_code transport_error = {}) {
    HttpRangeResult result;
    result.error = error;
    result.http_status = http_status;
    result.transport_error = transport_error;
    return result;
}

HttpRangeError map_url_error(HttpUrlError error) {
    switch (error) {
    case HttpUrlError::UnsupportedScheme:
        return HttpRangeError::UnsupportedScheme;
    case HttpUrlError::InvalidUrl:
        return HttpRangeError::InvalidUrl;
    case HttpUrlError::None:
        return HttpRangeError::None;
    }
    return HttpRangeError::InvalidUrl;
}

enum class HeaderLookupStatus { Missing, Found, Conflict };

struct HeaderLookup {
    HeaderLookupStatus status = HeaderLookupStatus::Missing;
    std::string value;
};

HeaderLookup find_consistent_header(const HttpResponseHead& response, std::string_view name) {
    HeaderLookup result;
    for (const HttpHeader& header : response.headers) {
        if (header.name != name) {
            continue;
        }
        if (result.status == HeaderLookupStatus::Missing) {
            result.status = HeaderLookupStatus::Found;
            result.value = header.value;
        } else if (result.value != header.value) {
            result.status = HeaderLookupStatus::Conflict;
            result.value.clear();
            return result;
        }
    }
    return result;
}

bool has_header(const HttpResponseHead& response, std::string_view name) {
    return std::any_of(response.headers.begin(), response.headers.end(),
                       [name](const HttpHeader& header) { return header.name == name; });
}

bool parse_unsigned(std::string_view text, std::uint64_t& value) {
    if (text.empty()) {
        return false;
    }
    std::uint64_t parsed = 0;
    for (const char character : text) {
        if (character < '0' || character > '9') {
            return false;
        }
        const std::uint64_t digit = static_cast<std::uint64_t>(character - '0');
        if (parsed > (std::numeric_limits<std::uint64_t>::max() - digit) / 10U) {
            return false;
        }
        parsed = parsed * 10U + digit;
    }
    value = parsed;
    return true;
}

struct ContentRange {
    std::uint64_t first = 0;
    std::uint64_t last = 0;
    std::uint64_t total = 0;
};

bool parse_content_range(std::string_view text, ContentRange& result) {
    constexpr std::string_view prefix = "bytes ";
    if (text.size() <= prefix.size()) {
        return false;
    }
    for (std::size_t index = 0; index < prefix.size(); ++index) {
        char character = text[index];
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character - 'A' + 'a');
        }
        if (character != prefix[index]) {
            return false;
        }
    }

    const std::string_view range = text.substr(prefix.size());
    const std::size_t dash = range.find('-');
    const std::size_t slash = range.find('/');
    if (dash == std::string_view::npos || slash == std::string_view::npos || dash == 0 ||
        dash >= slash || slash + 1 >= range.size() ||
        range.find('-', dash + 1) != std::string_view::npos ||
        range.find('/', slash + 1) != std::string_view::npos) {
        return false;
    }

    ContentRange parsed;
    if (!parse_unsigned(range.substr(0, dash), parsed.first) ||
        !parse_unsigned(range.substr(dash + 1, slash - dash - 1), parsed.last) ||
        !parse_unsigned(range.substr(slash + 1), parsed.total) || parsed.first > parsed.last ||
        parsed.last >= parsed.total) {
        return false;
    }
    result = parsed;
    return true;
}

bool is_redirect(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

std::string build_request(const HttpUrl& url, std::uint64_t first, std::uint64_t last) {
    std::string request = "GET ";
    request += url.target();
    request += " HTTP/1.1\r\nHost: ";
    request += url.host_header();
    request += "\r\nRange: bytes=";
    request += std::to_string(first);
    request += '-';
    request += std::to_string(last);
    request += "\r\nConnection: close\r\n\r\n";
    return request;
}

using Deadline = std::optional<std::chrono::steady_clock::time_point>;

std::chrono::milliseconds effective_timeout(std::chrono::milliseconds configured,
                                            const Deadline& deadline, bool& capped_by_total) {
    capped_by_total = false;
    if (!deadline) {
        return configured;
    }

    const auto now = std::chrono::steady_clock::now();
    if (now >= *deadline) {
        capped_by_total = true;
        return std::chrono::milliseconds{0};
    }

    auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - now);
    if (remaining.count() == 0) {
        remaining = std::chrono::milliseconds{1};
    }
    if (remaining < configured) {
        capped_by_total = true;
        return remaining;
    }
    return configured;
}

bool total_deadline_expired(const Deadline& deadline) {
    return deadline && std::chrono::steady_clock::now() >= *deadline;
}

HttpRangeError timeout_error(const Deadline& deadline, bool capped_by_total,
                             HttpRangeError phase_error) {
    return capped_by_total || total_deadline_expired(deadline) ? HttpRangeError::TotalTimeout
                                                               : phase_error;
}

} // namespace

HttpRangeClient::HttpRangeClient()
    : HttpRangeClient([]() { return std::make_unique<WinsockTcpTransport>(); }) {}

HttpRangeClient::HttpRangeClient(HttpTransportFactory transport_factory)
    : transport_factory_(std::move(transport_factory)) {}

HttpRangeResult HttpRangeClient::get(const HttpRangeRequest& request) {
    if (in_use_.test_and_set(std::memory_order_acquire)) {
        return failure(HttpRangeError::ConcurrentRequestNotAllowed);
    }
    AtomicFlagGuard request_guard(in_use_);

    if (!transport_factory_ || request.first_byte > request.last_byte ||
        request.timeouts.connect.count() <= 0 || request.timeouts.read.count() <= 0 ||
        request.timeouts.total.count() < 0) {
        return failure(HttpRangeError::InvalidRequest);
    }

    const std::uint64_t range_difference = request.last_byte - request.first_byte;
    if (range_difference == std::numeric_limits<std::uint64_t>::max()) {
        return failure(HttpRangeError::InvalidRequest);
    }
    const std::uint64_t requested_size = range_difference + 1U;
    const std::vector<std::uint8_t> empty_body;
    if (requested_size > empty_body.max_size()) {
        return failure(HttpRangeError::ResponseBodyTooLarge);
    }

    HttpUrl current_url;
    const HttpUrlError initial_url_error = HttpUrl::parse(request.url, current_url);
    if (initial_url_error != HttpUrlError::None) {
        return failure(map_url_error(initial_url_error));
    }

    Deadline deadline;
    if (request.timeouts.total.count() > 0) {
        deadline = std::chrono::steady_clock::now() + request.timeouts.total;
    }

    std::unordered_set<std::string> visited_urls;
    visited_urls.insert(current_url.canonical());
    std::size_t redirects_followed = 0;

    while (true) {
        if (total_deadline_expired(deadline)) {
            return failure(HttpRangeError::TotalTimeout);
        }

        std::unique_ptr<IHttpTransport> transport = transport_factory_();
        if (!transport) {
            return failure(HttpRangeError::TransportError);
        }
        TransportCloseGuard close_guard(*transport);

        bool capped_by_total = false;
        auto timeout = effective_timeout(request.timeouts.connect, deadline, capped_by_total);
        if (timeout.count() <= 0) {
            return failure(HttpRangeError::TotalTimeout);
        }

        HttpTransportResult transport_result =
            transport->connect(current_url.host(), current_url.port(), timeout);
        if (transport_result.status == HttpTransportStatus::Timeout) {
            return failure(
                timeout_error(deadline, capped_by_total, HttpRangeError::ConnectTimeout));
        }
        if (transport_result.status != HttpTransportStatus::Success) {
            return failure(HttpRangeError::TransportError, 0, transport_result.error);
        }

        const std::string request_text =
            build_request(current_url, request.first_byte, request.last_byte);
        timeout = effective_timeout(request.timeouts.read, deadline, capped_by_total);
        if (timeout.count() <= 0) {
            return failure(HttpRangeError::TotalTimeout);
        }
        transport_result =
            transport->write_all(reinterpret_cast<const std::uint8_t*>(request_text.data()),
                                 request_text.size(), timeout);
        if (transport_result.status == HttpTransportStatus::Timeout) {
            return failure(
                timeout_error(deadline, capped_by_total, HttpRangeError::TransportError));
        }
        if (transport_result.status != HttpTransportStatus::Success ||
            transport_result.bytes_transferred != request_text.size()) {
            return failure(HttpRangeError::TransportError, 0, transport_result.error);
        }

        HttpResponseParser parser(max_header_bytes);
        std::array<std::uint8_t, receive_buffer_bytes> receive_buffer{};
        while (parser.status() == HttpResponseParseStatus::NeedMore) {
            timeout = effective_timeout(request.timeouts.read, deadline, capped_by_total);
            if (timeout.count() <= 0) {
                return failure(HttpRangeError::TotalTimeout);
            }
            transport_result =
                transport->read_some(receive_buffer.data(), receive_buffer.size(), timeout);
            if (transport_result.status == HttpTransportStatus::Timeout) {
                return failure(
                    timeout_error(deadline, capped_by_total, HttpRangeError::ReadTimeout));
            }
            if (transport_result.status == HttpTransportStatus::Eof) {
                return failure(HttpRangeError::MalformedResponse);
            }
            if (transport_result.status != HttpTransportStatus::Success ||
                transport_result.bytes_transferred == 0 ||
                transport_result.bytes_transferred > receive_buffer.size()) {
                return failure(HttpRangeError::TransportError, 0, transport_result.error);
            }

            parser.consume(receive_buffer.data(), transport_result.bytes_transferred);
        }

        if (parser.status() == HttpResponseParseStatus::Error) {
            return failure(parser.error() == HttpResponseParseError::HeaderTooLarge
                               ? HttpRangeError::HeaderTooLarge
                               : HttpRangeError::MalformedResponse);
        }

        const HttpResponseHead& head = parser.response();
        const int status = head.status_code;
        if (is_redirect(status)) {
            const HeaderLookup location = find_consistent_header(head, "location");
            if (location.status == HeaderLookupStatus::Conflict) {
                return failure(HttpRangeError::ConflictingHeader, status);
            }
            if (location.status == HeaderLookupStatus::Missing || location.value.empty()) {
                return failure(HttpRangeError::RedirectError, status);
            }
            if (redirects_followed >= std::min(request.max_redirects, redirect_hard_limit)) {
                return failure(HttpRangeError::RedirectLimitExceeded, status);
            }

            HttpUrl redirected;
            const HttpUrlError redirect_error =
                HttpUrl::resolve(current_url, location.value, redirected);
            if (redirect_error != HttpUrlError::None) {
                return failure(map_url_error(redirect_error), status);
            }
            const std::string canonical = redirected.canonical();
            if (!visited_urls.insert(canonical).second) {
                return failure(HttpRangeError::RedirectLoop, status);
            }

            current_url = std::move(redirected);
            ++redirects_followed;
            continue;
        }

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

        if (has_header(head, "transfer-encoding")) {
            return failure(HttpRangeError::UnsupportedTransferEncoding, status);
        }

        const HeaderLookup length_header = find_consistent_header(head, "content-length");
        const HeaderLookup range_header = find_consistent_header(head, "content-range");
        if (length_header.status == HeaderLookupStatus::Conflict ||
            range_header.status == HeaderLookupStatus::Conflict) {
            return failure(HttpRangeError::ConflictingHeader, status);
        }
        if (length_header.status == HeaderLookupStatus::Missing ||
            range_header.status == HeaderLookupStatus::Missing) {
            return failure(HttpRangeError::MissingRequiredHeader, status);
        }

        std::uint64_t content_length = 0;
        ContentRange content_range;
        if (!parse_unsigned(length_header.value, content_length)) {
            return failure(HttpRangeError::ContentLengthMismatch, status);
        }
        if (!parse_content_range(range_header.value, content_range)) {
            return failure(HttpRangeError::ContentRangeMismatch, status);
        }
        if (content_range.first != request.first_byte || content_range.last > request.last_byte ||
            (content_range.last < request.last_byte &&
             content_range.last + 1U != content_range.total)) {
            return failure(HttpRangeError::ContentRangeMismatch, status);
        }

        const std::uint64_t returned_size = content_range.last - content_range.first + 1U;
        if (content_length != returned_size) {
            return failure(HttpRangeError::ContentLengthMismatch, status);
        }
        if (content_length > requested_size || content_length > empty_body.max_size()) {
            return failure(HttpRangeError::ResponseBodyTooLarge, status);
        }
        if (head.body_prefix.size() > content_length) {
            return failure(HttpRangeError::ContentLengthMismatch, status);
        }

        HttpRangeResult result;
        result.error = HttpRangeError::None;
        result.http_status = status;
        result.response.first_byte = content_range.first;
        result.response.last_byte = content_range.last;
        result.response.total_size = content_range.total;
        result.response.effective_url = current_url.canonical();
        try {
            result.response.body.reserve(static_cast<std::size_t>(content_length));
            result.response.body.insert(result.response.body.end(), head.body_prefix.begin(),
                                        head.body_prefix.end());
        } catch (const std::bad_alloc&) {
            return failure(HttpRangeError::ResponseBodyTooLarge, status);
        }

        while (result.response.body.size() < content_length) {
            timeout = effective_timeout(request.timeouts.read, deadline, capped_by_total);
            if (timeout.count() <= 0) {
                return failure(HttpRangeError::TotalTimeout, status);
            }

            const std::size_t remaining =
                static_cast<std::size_t>(content_length) - result.response.body.size();
            transport_result = transport->read_some(
                receive_buffer.data(), std::min(receive_buffer.size(), remaining), timeout);
            if (transport_result.status == HttpTransportStatus::Timeout) {
                return failure(
                    timeout_error(deadline, capped_by_total, HttpRangeError::ReadTimeout), status);
            }
            if (transport_result.status == HttpTransportStatus::Eof) {
                return failure(HttpRangeError::ShortBody, status);
            }
            if (transport_result.status != HttpTransportStatus::Success ||
                transport_result.bytes_transferred == 0 ||
                transport_result.bytes_transferred > remaining) {
                return failure(HttpRangeError::TransportError, status, transport_result.error);
            }

            try {
                result.response.body.insert(
                    result.response.body.end(), receive_buffer.begin(),
                    receive_buffer.begin() +
                        static_cast<std::ptrdiff_t>(transport_result.bytes_transferred));
            } catch (const std::bad_alloc&) {
                return failure(HttpRangeError::ResponseBodyTooLarge, status);
            }
        }
        if (total_deadline_expired(deadline)) {
            return failure(HttpRangeError::TotalTimeout, status);
        }
        return result;
    }
}

const char* http_range_error_name(HttpRangeError error) noexcept {
    switch (error) {
    case HttpRangeError::None:
        return "none";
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
    case HttpRangeError::TotalTimeout:
        return "total timeout";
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
