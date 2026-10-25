#include "Media/Http/HttpRangeClient.h"
#include "Media/Http/WinHttpRangeBackend.h"

#include "Tests/Support/LoopbackHttpServer.h"
#include "Tests/Support/TestRunner.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using miniav::test::LoopbackHttpReply;
using miniav::test::LoopbackHttpServer;

struct FakeExchange {
    HttpBackendOpenResult head;
    std::string body;
    std::string requested_url;
    std::uint64_t requested_first = 0;
    std::uint64_t requested_last = 0;
    std::error_code read_end_error;
    bool destroyed = false;
};

class FakeBackend final : public IHttpRangeBackend {
  public:
    explicit FakeBackend(std::shared_ptr<FakeExchange> exchange) : exchange_(std::move(exchange)) {}
    ~FakeBackend() override {
        exchange_->destroyed = true;
    }

    HttpBackendOpenResult open(const HttpUrl& url, std::uint64_t first, std::uint64_t last,
                               const HttpTimeouts&) override {
        exchange_->requested_url = url.canonical();
        exchange_->requested_first = first;
        exchange_->requested_last = last;
        return exchange_->head;
    }

    HttpBackendReadResult read_some(std::uint8_t* destination, std::size_t capacity) override {
        const std::size_t count = std::min(capacity, exchange_->body.size() - offset_);
        if (count == 0)
            return {HttpBackendError::None, exchange_->read_end_error, 0, true};
        std::memcpy(destination, exchange_->body.data() + offset_, count);
        offset_ += count;
        return {HttpBackendError::None, {}, count, false};
    }
    void cancel() noexcept override {}

  private:
    std::shared_ptr<FakeExchange> exchange_;
    std::size_t offset_ = 0;
};

std::shared_ptr<FakeExchange> fake(int status, std::string body,
                                   std::vector<HttpHeaderField> headers = {}) {
    auto exchange = std::make_shared<FakeExchange>();
    exchange->head.error = HttpBackendError::None;
    exchange->head.http_status = status;
    exchange->head.headers = std::move(headers);
    exchange->body = std::move(body);
    return exchange;
}

std::vector<HttpHeaderField> range_headers(std::uint64_t first, std::uint64_t last,
                                           std::uint64_t total, std::size_t length) {
    return {{"Content-Range", "bytes " + std::to_string(first) + "-" + std::to_string(last) + "/" +
                                  std::to_string(total)},
            {"Content-Length", std::to_string(length)}};
}

HttpRangeRequest request(std::string url = "http://example.test/media.bin", std::uint64_t first = 0,
                         std::uint64_t last = 3) {
    HttpRangeRequest value;
    value.url = std::move(url);
    value.first_byte = first;
    value.last_byte = last;
    value.timeouts.connect = 200ms;
    value.timeouts.read = 200ms;
    return value;
}

HttpRangeResult run_fake(const std::vector<std::shared_ptr<FakeExchange>>& exchanges,
                         const HttpRangeRequest& value) {
    auto index = std::make_shared<std::size_t>(0);
    HttpRangeClient client([exchanges, index]() -> std::unique_ptr<IHttpRangeBackend> {
        if (*index >= exchanges.size())
            return nullptr;
        return std::make_unique<FakeBackend>(exchanges[(*index)++]);
    });
    return client.get(value);
}

bool fake_success_and_end_truncation() {
    auto normal = fake(206, "cdef", range_headers(2, 5, 8, 4));
    const auto result = run_fake({normal}, request("http://example.test/x", 2, 5));
    auto end = fake(206, "ij", range_headers(8, 9, 10, 2));
    const auto end_result = run_fake({end}, request("http://example.test/end", 8, 15));
    auto one = fake(206, "z", range_headers(0, 0, 1, 1));
    const auto one_result = run_fake({one}, request("http://example.test/one", 0, 0));
    return result.error == HttpRangeError::None && result.http_status == 206 &&
           std::string(result.response.body.begin(), result.response.body.end()) == "cdef" &&
           result.response.total_size == 8 && normal->requested_first == 2 &&
           normal->requested_last == 5 && normal->destroyed &&
           end_result.error == HttpRangeError::None && end_result.response.last_byte == 9 &&
           end_result.response.total_size == 10 && end->destroyed &&
           one_result.error == HttpRangeError::None && one_result.response.body.size() == 1 &&
           one_result.response.body[0] == 'z';
}

bool fake_status_and_empty_error_body() {
    const std::pair<int, HttpRangeError> cases[] = {{200, HttpRangeError::RangeNotSupported},
                                                    {403, HttpRangeError::Forbidden},
                                                    {404, HttpRangeError::NotFound},
                                                    {416, HttpRangeError::RangeNotSatisfiable},
                                                    {500, HttpRangeError::UnexpectedHttpStatus}};
    for (const auto& item : cases) {
        auto exchange = fake(item.first, "error page");
        const auto result = run_fake({exchange}, request());
        if (result.error != item.second || result.http_status != item.first ||
            !result.response.body.empty() || !exchange->destroyed)
            return false;
    }
    return true;
}

bool fake_header_validation() {
    struct Case {
        std::vector<HttpHeaderField> headers;
        std::string body;
        HttpRangeError expected;
    };
    const Case cases[] = {
        {{{"Content-Length", "4"}}, "abcd", HttpRangeError::MissingRequiredHeader},
        {{{"Content-Range", "bytes 0-3/8"}}, "abcd", HttpRangeError::MissingRequiredHeader},
        {{{"Content-Range", "bytes 0-3/8"}, {"Content-Length", "4"}, {"Content-Length", "5"}},
         "abcd",
         HttpRangeError::ConflictingHeader},
        {{{"Content-Range", "bytes 0-3/8"},
          {"Content-Range", "bytes 1-4/8"},
          {"Content-Length", "4"}},
         "abcd",
         HttpRangeError::ConflictingHeader},
        {range_headers(1, 4, 8, 4), "abcd", HttpRangeError::ContentRangeMismatch},
        {range_headers(0, 1, 8, 2), "ab", HttpRangeError::ContentRangeMismatch},
        {range_headers(0, 3, 8, 3), "abc", HttpRangeError::ContentLengthMismatch},
        {range_headers(0, 3, 8, 4), "ab", HttpRangeError::ShortBody},
        {{{"Content-Range", "bytes 0-3/8"}, {"Content-Length", "4"}, {"Content-Encoding", "gzip"}},
         "abcd",
         HttpRangeError::UnsupportedContentEncoding},
        {{{"Content-Range", "bytes 0-3/8"},
          {"Content-Length", "4"},
          {"Transfer-Encoding", "chunked"}},
         "abcd",
         HttpRangeError::UnsupportedTransferEncoding}};
    for (const auto& item : cases) {
        auto exchange = fake(206, item.body, item.headers);
        const auto result = run_fake({exchange}, request());
        if (result.error != item.expected || !result.response.body.empty()) {
            std::cerr << "header case expected " << http_range_error_name(item.expected) << " got "
                      << http_range_error_name(result.error) << '\n';
            return false;
        }
    }
    return true;
}

bool short_response_preserves_system_error() {
    auto exchange = fake(206, "ab", range_headers(0, 3, 4, 4));
    exchange->read_end_error = std::make_error_code(std::errc::connection_reset);
    const auto result = run_fake({exchange}, request());
    return result.error == HttpRangeError::ShortBody && result.response.body.empty() &&
           result.transport_error == exchange->read_end_error;
}

bool fake_redirect_policy() {
    auto first = fake(302, "", {{"Location", "http://other.test/clip"}});
    auto second = fake(206, "done", range_headers(0, 3, 4, 4));
    const auto result = run_fake({first, second}, request());
    if (result.error != HttpRangeError::None || second->requested_url != "http://other.test/clip" ||
        second->requested_first != 0 || second->requested_last != 3 || !first->destroyed ||
        !second->destroyed)
        return false;

    auto loop = fake(302, "", {{"Location", "/media.bin"}});
    auto forbidden_scheme = fake(302, "", {{"Location", "https://other.test/clip"}});
    auto conflicting = fake(302, "", {{"Location", "/a"}, {"Location", "/b"}});
    auto missing = fake(302, "", {});
    return run_fake({loop}, request()).error == HttpRangeError::RedirectLoop &&
           run_fake({forbidden_scheme}, request()).error == HttpRangeError::UnsupportedScheme &&
           run_fake({conflicting}, request()).error == HttpRangeError::ConflictingHeader &&
           run_fake({missing}, request()).error == HttpRangeError::RedirectError;
}

bool fake_redirect_limit() {
    std::vector<std::shared_ptr<FakeExchange>> exchanges;
    for (int i = 1; i <= 4; ++i) {
        exchanges.push_back(fake(302, "", {{"Location", "/hop" + std::to_string(i)}}));
    }
    if (run_fake(exchanges, request()).error != HttpRangeError::RedirectLimitExceeded) {
        return false;
    }
    auto lowered = request();
    lowered.max_redirects = 1;
    return run_fake(exchanges, lowered).error == HttpRangeError::RedirectLimitExceeded;
}

bool invalid_request_does_not_open_backend() {
    auto unused = fake(206, "done", range_headers(0, 3, 4, 4));
    auto reversed = request();
    reversed.first_byte = 4;
    reversed.last_byte = 3;
    auto oversized = request();
    oversized.max_body_bytes = 2;
    auto beyond_default = request();
    beyond_default.last_byte = 512U * 1024U;
    auto deadline = request();
    deadline.timeouts.total = 100ms;
    auto unsupported = request("https://example.test/file");
    return run_fake({unused}, reversed).error == HttpRangeError::InvalidRequest &&
           run_fake({unused}, oversized).error == HttpRangeError::ResponseBodyTooLarge &&
           request().max_body_bytes == 512U * 1024U &&
           run_fake({unused}, beyond_default).error == HttpRangeError::ResponseBodyTooLarge &&
           run_fake({unused}, deadline).error == HttpRangeError::InvalidRequest &&
           run_fake({unused}, unsupported).error == HttpRangeError::UnsupportedScheme &&
           unused->requested_url.empty();
}

bool same_client_rejects_concurrent_request() {
    struct HoldingBackend final : IHttpRangeBackend {
        std::promise<void>& entered;
        std::shared_future<void> release;
        HoldingBackend(std::promise<void>& value, std::shared_future<void> wait)
            : entered(value), release(std::move(wait)) {}
        HttpBackendOpenResult open(const HttpUrl&, std::uint64_t, std::uint64_t,
                                   const HttpTimeouts&) override {
            entered.set_value();
            release.wait();
            return {HttpBackendError::None, {}, 206, range_headers(0, 3, 4, 4)};
        }
        HttpBackendReadResult read_some(std::uint8_t* destination, std::size_t capacity) override {
            if (capacity < 4)
                return {};
            std::memcpy(destination, "done", 4);
            return {HttpBackendError::None, {}, 4, false};
        }
        void cancel() noexcept override {}
    };
    std::promise<void> entered;
    std::promise<void> release_promise;
    auto release = release_promise.get_future().share();
    HttpRangeClient client([&]() -> std::unique_ptr<IHttpRangeBackend> {
        return std::make_unique<HoldingBackend>(entered, release);
    });
    auto first = std::async(std::launch::async, [&]() { return client.get(request()); });
    entered.get_future().wait();
    const auto second = client.get(request());
    release_promise.set_value();
    return second.error == HttpRangeError::ConcurrentRequestNotAllowed &&
           first.get().error == HttpRangeError::None;
}

struct CancelState {
    std::promise<void> entered;
    std::mutex mutex;
    std::condition_variable wake;
    bool cancelled = false;
    std::atomic<int> cancel_calls{0};
};

class CancelBackend final : public IHttpRangeBackend {
  public:
    CancelBackend(std::shared_ptr<CancelState> state, bool block_in_open)
        : state_(std::move(state)), block_in_open_(block_in_open) {}

    HttpBackendOpenResult open(const HttpUrl&, std::uint64_t, std::uint64_t,
                               const HttpTimeouts&) override {
        if (block_in_open_)
            wait_for_cancel();
        return {HttpBackendError::None, {}, 206, range_headers(0, 3, 4, 4)};
    }

    HttpBackendReadResult read_some(std::uint8_t* destination, std::size_t capacity) override {
        if (!block_in_open_)
            wait_for_cancel();
        if (capacity < 4)
            return {};
        std::memcpy(destination, "done", 4);
        return {HttpBackendError::None, {}, 4, false};
    }

    void cancel() noexcept override {
        state_->cancel_calls.fetch_add(1);
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->cancelled = true;
        }
        state_->wake.notify_all();
    }

  private:
    void wait_for_cancel() {
        state_->entered.set_value();
        std::unique_lock<std::mutex> lock(state_->mutex);
        state_->wake.wait(lock, [this] { return state_->cancelled; });
    }

    std::shared_ptr<CancelState> state_;
    bool block_in_open_ = false;
};

bool fake_cancel_while_open_or_read() {
    for (const bool block_in_open : {true, false}) {
        auto state = std::make_shared<CancelState>();
        HttpRangeClient client([state, block_in_open]() -> std::unique_ptr<IHttpRangeBackend> {
            return std::make_unique<CancelBackend>(state, block_in_open);
        });
        auto entered = state->entered.get_future();
        auto work = std::async(std::launch::async, [&] { return client.get(request()); });
        entered.wait();
        auto first_cancel = std::async(std::launch::async, [&] { client.cancel(); });
        auto second_cancel = std::async(std::launch::async, [&] { client.cancel(); });
        first_cancel.get();
        second_cancel.get();
        const auto result = work.get();
        client.cancel();
        if (result.error != HttpRangeError::Cancelled || !result.response.body.empty() ||
            state->cancel_calls.load() != 1 ||
            client.get(request()).error != HttpRangeError::Cancelled)
            return false;
    }
    HttpRangeClient client;
    client.cancel();
    auto completed = fake(206, "done", range_headers(0, 3, 4, 4));
    HttpRangeClient completed_client([completed]() -> std::unique_ptr<IHttpRangeBackend> {
        return std::make_unique<FakeBackend>(completed);
    });
    const auto published = completed_client.get(request());
    completed_client.cancel();
    return client.get(request()).error == HttpRangeError::Cancelled &&
           published.error == HttpRangeError::None && published.response.body.size() == 4 &&
           completed_client.get(request()).error == HttpRangeError::Cancelled;
}

std::string partial_response(std::uint64_t first, std::uint64_t last, std::uint64_t total,
                             const std::string& body) {
    return "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes " + std::to_string(first) + "-" +
           std::to_string(last) + "/" + std::to_string(total) +
           "\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" +
           body;
}

std::string loopback_url(const LoopbackHttpServer& server, const std::string& path = "/media") {
    return "http://127.0.0.1:" + std::to_string(server.port()) + path;
}

class ReadNotifyingBackend final : public IHttpRangeBackend {
  public:
    explicit ReadNotifyingBackend(std::shared_ptr<std::promise<void>> entered)
        : delegate_(make_winhttp_range_backend()), entered_(std::move(entered)) {}

    HttpBackendOpenResult open(const HttpUrl& url, std::uint64_t first, std::uint64_t last,
                               const HttpTimeouts& timeouts) override {
        return delegate_->open(url, first, last, timeouts);
    }

    HttpBackendReadResult read_some(std::uint8_t* destination, std::size_t capacity) override {
        if (++read_calls_ == 2) {
            entered_->set_value();
        }
        return delegate_->read_some(destination, capacity);
    }

    void cancel() noexcept override {
        delegate_->cancel();
    }

  private:
    std::unique_ptr<IHttpRangeBackend> delegate_;
    std::shared_ptr<std::promise<void>> entered_;
    int read_calls_ = 0;
};

bool real_winhttp_cancel_header_wait() {
    std::promise<void> received;
    auto received_future = received.get_future();
    LoopbackHttpServer server(
        [&](const std::string&, std::size_t) {
            received.set_value();
            return LoopbackHttpReply{{{partial_response(0, 3, 4, "done"), 2500ms}}};
        },
        1);
    if (!server.valid())
        return false;

    HttpRangeClient client;
    auto value = request(loopback_url(server));
    value.timeouts.connect = 3s;
    value.timeouts.read = 5s;
    auto work = std::async(std::launch::async, [&] { return client.get(value); });
    received_future.wait();
    const auto started = std::chrono::steady_clock::now();
    client.cancel();
    const auto elapsed = std::chrono::steady_clock::now() - started;
    const auto result = work.get();
    std::cout << "[ MEASURE  ] header cancel "
              << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << " ms\n";
    return result.error == HttpRangeError::Cancelled && result.response.body.empty() &&
           elapsed < 1500ms;
}

bool real_winhttp_cancel_body_wait() {
    auto read_entered = std::make_shared<std::promise<void>>();
    auto read_future = read_entered->get_future();
    LoopbackHttpServer server(
        [](const std::string&, std::size_t) {
            return LoopbackHttpReply{
                {{"HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 0-3/4\r\n"
                  "Content-Length: 4\r\nConnection: close\r\n\r\n",
                  0ms},
                 {"d", 0ms},
                 {"one", 2500ms}}};
        },
        1);
    if (!server.valid())
        return false;

    HttpRangeClient client([read_entered]() -> std::unique_ptr<IHttpRangeBackend> {
        return std::make_unique<ReadNotifyingBackend>(read_entered);
    });
    auto value = request(loopback_url(server));
    value.timeouts.connect = 3s;
    value.timeouts.read = 5s;
    auto work = std::async(std::launch::async, [&] { return client.get(value); });
    read_future.wait();
    const auto started = std::chrono::steady_clock::now();
    client.cancel();
    const auto elapsed = std::chrono::steady_clock::now() - started;
    const auto result = work.get();
    std::cout << "[ MEASURE  ] body cancel "
              << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << " ms\n";
    return result.error == HttpRangeError::Cancelled && result.response.body.empty() &&
           elapsed < 1500ms;
}

bool real_winhttp_range_and_bytes() {
    std::atomic<bool> request_ok{false};
    LoopbackHttpServer server(
        [&](const std::string& raw, std::size_t) {
            request_ok.store(raw.find("GET /media HTTP/1.1") != std::string::npos &&
                             raw.find("Range: bytes=2-5") != std::string::npos &&
                             raw.find("Accept-Encoding: identity") != std::string::npos);
            return LoopbackHttpReply{{{partial_response(2, 5, 8, "cdef"), 0ms}}};
        },
        1);
    if (!server.valid())
        return false;
    const auto result = HttpRangeClient().get(request(loopback_url(server), 2, 5));
    if (result.error != HttpRangeError::None) {
        std::cerr << "real range: " << http_range_error_name(result.error)
                  << " system=" << result.transport_error.value() << '\n';
    }
    return result.error == HttpRangeError::None && request_ok.load() &&
           std::string(result.response.body.begin(), result.response.body.end()) == "cdef";
}

bool real_winhttp_redirect_limit_and_range() {
    std::atomic<int> seen{0};
    std::atomic<bool> range_ok{true};
    LoopbackHttpServer server(
        [&](const std::string& raw, std::size_t index) {
            seen.fetch_add(1);
            if (raw.find("Range: bytes=0-3") == std::string::npos)
                range_ok.store(false);
            if (index < 3) {
                return LoopbackHttpReply{
                    {{"HTTP/1.1 302 Found\r\nLocation: /hop" + std::to_string(index + 1) +
                          "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                      0ms}}};
            }
            return LoopbackHttpReply{{{partial_response(0, 3, 4, "done"), 0ms}}};
        },
        4);
    if (!server.valid())
        return false;
    const auto result = HttpRangeClient().get(request(loopback_url(server)));
    return result.error == HttpRangeError::None && seen.load() == 4 && range_ok.load() &&
           result.response.effective_url == loopback_url(server, "/hop3");
}

bool real_winhttp_http_status_and_short_body() {
    LoopbackHttpServer not_found(
        [](const std::string&, std::size_t) {
            return LoopbackHttpReply{{{"HTTP/1.1 404 Not Found\r\nContent-Length: 5\r\n"
                                       "Connection: close\r\n\r\nerror",
                                       0ms}}};
        },
        1);
    if (!not_found.valid())
        return false;
    const auto bad = HttpRangeClient().get(request(loopback_url(not_found)));
    LoopbackHttpServer short_server(
        [](const std::string&, std::size_t) {
            return LoopbackHttpReply{{{"HTTP/1.1 206 Partial Content\r\n"
                                       "Content-Range: bytes 0-3/4\r\nContent-Length: 4\r\n"
                                       "Connection: close\r\n\r\nab",
                                       0ms}}};
        },
        1);
    if (!short_server.valid())
        return false;
    const auto short_result = HttpRangeClient().get(request(loopback_url(short_server)));
    if (short_result.error != HttpRangeError::ShortBody) {
        std::cerr << "short body got " << http_range_error_name(short_result.error)
                  << " system=" << short_result.transport_error.value() << '\n';
    }
    return bad.error == HttpRangeError::NotFound && bad.response.body.empty() &&
           short_result.error == HttpRangeError::ShortBody && short_result.response.body.empty();
}

bool real_winhttp_error_statuses() {
    const std::pair<int, HttpRangeError> cases[] = {{200, HttpRangeError::RangeNotSupported},
                                                    {403, HttpRangeError::Forbidden},
                                                    {416, HttpRangeError::RangeNotSatisfiable}};
    for (const auto& item : cases) {
        LoopbackHttpServer server(
            [status = item.first](const std::string&, std::size_t) {
                return LoopbackHttpReply{{{"HTTP/1.1 " + std::to_string(status) +
                                               " Error\r\nContent-Length: 5\r\n"
                                               "Connection: close\r\n\r\nerror",
                                           0ms}}};
            },
            1);
        if (!server.valid())
            return false;
        const auto result = HttpRangeClient().get(request(loopback_url(server)));
        if (result.error != item.second || !result.response.body.empty())
            return false;
    }
    return true;
}

bool real_winhttp_fourth_redirect_rejected() {
    std::atomic<int> seen{0};
    LoopbackHttpServer server(
        [&](const std::string&, std::size_t index) {
            seen.fetch_add(1);
            return LoopbackHttpReply{
                {{"HTTP/1.1 302 Found\r\nLocation: /hop" + std::to_string(index + 1) +
                      "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                  0ms}}};
        },
        4);
    if (!server.valid())
        return false;
    const auto result = HttpRangeClient().get(request(loopback_url(server)));
    return result.error == HttpRangeError::RedirectLimitExceeded && seen.load() == 4;
}

bool real_winhttp_cross_host_redirect() {
    std::atomic<bool> range_ok{false};
    LoopbackHttpServer target(
        [&](const std::string& raw, std::size_t) {
            range_ok.store(raw.find("GET /final HTTP/1.1") != std::string::npos &&
                           raw.find("Range: bytes=0-3") != std::string::npos);
            return LoopbackHttpReply{{{partial_response(0, 3, 4, "done"), 0ms}}};
        },
        1);
    if (!target.valid())
        return false;
    const std::string location = "http://localhost:" + std::to_string(target.port()) + "/final";
    LoopbackHttpServer redirect(
        [&](const std::string&, std::size_t) {
            return LoopbackHttpReply{{{"HTTP/1.1 302 Found\r\nLocation: " + location +
                                           "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                                       0ms}}};
        },
        1);
    if (!redirect.valid())
        return false;
    auto value = request(loopback_url(redirect));
    value.timeouts.connect = 8s;
    const auto result = HttpRangeClient().get(value);
    if (result.error != HttpRangeError::None || !range_ok.load() ||
        result.response.effective_url != location) {
        std::cerr << "cross host: " << http_range_error_name(result.error)
                  << " system=" << result.transport_error.value()
                  << " effective=" << result.response.effective_url << " range=" << range_ok.load()
                  << " target=" << target.error() << '\n';
    }
    return result.error == HttpRangeError::None && range_ok.load() &&
           result.response.effective_url == location;
}

bool real_winhttp_missing_range_header() {
    LoopbackHttpServer server(
        [](const std::string&, std::size_t) {
            return LoopbackHttpReply{{{"HTTP/1.1 206 Partial Content\r\n"
                                       "Content-Length: 4\r\nConnection: close\r\n\r\ndone",
                                       0ms}}};
        },
        1);
    if (!server.valid())
        return false;
    const auto result = HttpRangeClient().get(request(loopback_url(server)));
    return result.error == HttpRangeError::MissingRequiredHeader && result.response.body.empty();
}

bool real_winhttp_read_timeout() {
    LoopbackHttpServer server(
        [](const std::string&, std::size_t) {
            return LoopbackHttpReply{
                {{"HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 0-3/4\r\n"
                  "Content-Length: 4\r\nConnection: close\r\n\r\n",
                  0ms},
                 {"done", 2500ms}}};
        },
        1);
    if (!server.valid())
        return false;
    auto value = request(loopback_url(server));
    value.timeouts.read = 1000ms;
    const auto started = std::chrono::steady_clock::now();
    const auto result = HttpRangeClient().get(value);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    std::cout << "[ MEASURE  ] body timeout "
              << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
              << " ms (configured 1000 ms)\n";
    if (result.error != HttpRangeError::ReadTimeout) {
        std::cerr << "read timeout got " << http_range_error_name(result.error)
                  << " system=" << result.transport_error.value() << '\n';
    }
    return result.error == HttpRangeError::ReadTimeout && result.response.body.empty() &&
           elapsed < 2s;
}

bool real_winhttp_duplicate_headers() {
    LoopbackHttpServer server(
        [](const std::string&, std::size_t) {
            return LoopbackHttpReply{{{"HTTP/1.1 206 Partial Content\r\n"
                                       "Content-Range: bytes 0-3/4\r\n"
                                       "Content-Range: bytes 1-4/8\r\n"
                                       "Content-Length: 4\r\nConnection: close\r\n\r\ndone",
                                       0ms}}};
        },
        1);
    if (!server.valid())
        return false;
    const auto result = HttpRangeClient().get(request(loopback_url(server)));
    return result.error == HttpRangeError::ConflictingHeader && result.response.body.empty();
}

bool real_winhttp_slow_body_progress_is_not_idle() {
    LoopbackHttpServer server(
        [](const std::string&, std::size_t) {
            return LoopbackHttpReply{
                {{"HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 0-3/4\r\n"
                  "Content-Length: 4\r\nConnection: close\r\n\r\n",
                  0ms},
                 {"d", 120ms},
                 {"o", 120ms},
                 {"n", 120ms},
                 {"e", 120ms}}};
        },
        1);
    if (!server.valid())
        return false;
    auto value = request(loopback_url(server));
    value.timeouts.connect = 2s;
    value.timeouts.read = 300ms;
    const auto result = HttpRangeClient().get(value);
    return result.error == HttpRangeError::None &&
           std::string(result.response.body.begin(), result.response.body.end()) == "done";
}

bool real_winhttp_default_capacity_and_escaped_target() {
    std::string body(512U * 1024U, '\0');
    for (std::size_t index = 0; index < body.size(); ++index) {
        body[index] = static_cast<char>(index % 251);
    }
    std::atomic<bool> target_ok{false};
    LoopbackHttpServer server(
        [&](const std::string& raw, std::size_t) {
            target_ok.store(raw.find("GET /a//clip%20name?token=%2F HTTP/1.1\r\n") == 0);
            return LoopbackHttpReply{
                {{partial_response(0, body.size() - 1, body.size(), body), 0ms}}};
        },
        1);
    if (!server.valid())
        return false;
    auto value = request(loopback_url(server, "/a//clip%20name?token=%2F"), 0, body.size() - 1);
    value.timeouts.read = 2s;
    const auto result = HttpRangeClient().get(value);
    return result.error == HttpRangeError::None && target_ok.load() &&
           std::equal(result.response.body.begin(), result.response.body.end(),
                      reinterpret_cast<const std::uint8_t*>(body.data()),
                      reinterpret_cast<const std::uint8_t*>(body.data() + body.size()));
}

bool real_winhttp_header_timeout() {
    LoopbackHttpServer server(
        [](const std::string&, std::size_t) {
            return LoopbackHttpReply{{{partial_response(0, 3, 4, "done"), 1000ms}}};
        },
        1);
    if (!server.valid())
        return false;
    auto value = request(loopback_url(server, "/header-timeout"));
    value.timeouts.connect = 2s;
    value.timeouts.read = 300ms;
    const auto started = std::chrono::steady_clock::now();
    const auto result = HttpRangeClient().get(value);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    std::cout << "[ MEASURE  ] header timeout "
              << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
              << " ms (configured 300 ms)\n";
    if (result.error != HttpRangeError::ReadTimeout) {
        std::cerr << "header timeout: " << http_range_error_name(result.error) << '\n';
    }
    return result.error == HttpRangeError::ReadTimeout && elapsed < 800ms &&
           result.response.body.empty();
}

} // 匿名命名空间

int main() {
    const miniav::test::TestCase tests[] = {
        {"fake success and terminal truncation", fake_success_and_end_truncation},
        {"status and empty error body", fake_status_and_empty_error_body},
        {"header and byte validation", fake_header_validation},
        {"short response preserves system error", short_response_preserves_system_error},
        {"redirect policy", fake_redirect_policy},
        {"redirect hard limit", fake_redirect_limit},
        {"invalid request does not open backend", invalid_request_does_not_open_backend},
        {"same client rejects concurrent request", same_client_rejects_concurrent_request},
        {"fake cancel during open and read", fake_cancel_while_open_or_read},
        {"real WinHTTP cancel during header wait", real_winhttp_cancel_header_wait},
        {"real WinHTTP cancel during body wait", real_winhttp_cancel_body_wait},
        {"real WinHTTP Range and bytes", real_winhttp_range_and_bytes},
        {"real WinHTTP three redirects", real_winhttp_redirect_limit_and_range},
        {"real WinHTTP status and short body", real_winhttp_http_status_and_short_body},
        {"real WinHTTP 200 403 416", real_winhttp_error_statuses},
        {"real WinHTTP fourth redirect rejected", real_winhttp_fourth_redirect_rejected},
        {"real WinHTTP cross-host redirect", real_winhttp_cross_host_redirect},
        {"real WinHTTP missing Range header", real_winhttp_missing_range_header},
        {"real WinHTTP read timeout", real_winhttp_read_timeout},
        {"real WinHTTP duplicate headers", real_winhttp_duplicate_headers},
        {"real WinHTTP slow body progress is not idle",
         real_winhttp_slow_body_progress_is_not_idle},
        {"real WinHTTP default capacity and escaped target",
         real_winhttp_default_capacity_and_escaped_target},
        {"real WinHTTP header timeout", real_winhttp_header_timeout},
    };
    return miniav::test::run_test_cases("http_range", tests);
}
