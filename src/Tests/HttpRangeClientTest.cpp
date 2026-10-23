#include "Media/Http/HttpRangeClient.h"

#include "Media/Http/HttpResponseParser.h"
#include "Media/Http/HttpUrl.h"
#include "Media/Http/WinsockTcpTransport.h"
#include "Tests/Support/LoopbackHttpServer.h"
#include "Tests/Support/TestRunner.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

struct ScriptedRead {
    HttpTransportStatus status = HttpTransportStatus::Success;
    std::string bytes;
    std::error_code error;
    std::chrono::milliseconds delay{0};
};

struct ScriptedExchange {
    std::string expected_host;
    std::uint16_t expected_port = 80;
    HttpTransportStatus connect_status = HttpTransportStatus::Success;
    std::chrono::milliseconds connect_delay{0};
    std::atomic<bool>* connect_entered = nullptr;
    std::vector<ScriptedRead> reads;

    std::string actual_host;
    std::uint16_t actual_port = 0;
    std::string request;
    bool closed = false;
};

struct ScriptedScenario {
    std::vector<std::shared_ptr<ScriptedExchange>> exchanges;
    std::size_t next_exchange = 0;
};

class ScriptedTransport final : public IHttpTransport {
  public:
    explicit ScriptedTransport(std::shared_ptr<ScriptedExchange> exchange)
        : exchange_(std::move(exchange)) {}

    HttpTransportResult connect(const std::string& host, std::uint16_t port,
                                std::chrono::milliseconds) override {
        exchange_->actual_host = host;
        exchange_->actual_port = port;
        if (exchange_->connect_entered != nullptr) {
            exchange_->connect_entered->store(true, std::memory_order_release);
        }
        if (exchange_->connect_delay.count() > 0) {
            std::this_thread::sleep_for(exchange_->connect_delay);
        }
        return {exchange_->connect_status, 0, {}};
    }

    HttpTransportResult write_all(const std::uint8_t* data, std::size_t size,
                                  std::chrono::milliseconds) override {
        exchange_->request.assign(reinterpret_cast<const char*>(data), size);
        return {HttpTransportStatus::Success, size, {}};
    }

    HttpTransportResult read_some(std::uint8_t* destination, std::size_t capacity,
                                  std::chrono::milliseconds) override {
        if (read_index_ >= exchange_->reads.size()) {
            return {HttpTransportStatus::Eof, 0, {}};
        }

        ScriptedRead& read = exchange_->reads[read_index_];
        if (read_offset_ == 0 && read.delay.count() > 0) {
            std::this_thread::sleep_for(read.delay);
        }
        if (read.status != HttpTransportStatus::Success) {
            ++read_index_;
            return {read.status, 0, read.error};
        }

        const std::size_t available = read.bytes.size() - read_offset_;
        const std::size_t amount = std::min(capacity, available);
        std::copy_n(reinterpret_cast<const std::uint8_t*>(read.bytes.data()) +
                        static_cast<std::ptrdiff_t>(read_offset_),
                    amount, destination);
        read_offset_ += amount;
        if (read_offset_ == read.bytes.size()) {
            ++read_index_;
            read_offset_ = 0;
        }
        return {HttpTransportStatus::Success, amount, {}};
    }

    void close() noexcept override {
        exchange_->closed = true;
    }

  private:
    std::shared_ptr<ScriptedExchange> exchange_;
    std::size_t read_index_ = 0;
    std::size_t read_offset_ = 0;
};

std::shared_ptr<ScriptedExchange> scripted_response(std::vector<std::string> chunks,
                                                    std::string host = "example.test",
                                                    std::uint16_t port = 80) {
    auto exchange = std::make_shared<ScriptedExchange>();
    exchange->expected_host = std::move(host);
    exchange->expected_port = port;
    for (std::string& chunk : chunks) {
        exchange->reads.push_back({HttpTransportStatus::Success, std::move(chunk), {}});
    }
    return exchange;
}

HttpRangeResult execute_script(const std::shared_ptr<ScriptedScenario>& scenario,
                               const HttpRangeRequest& request) {
    HttpRangeClient client([scenario]() -> std::unique_ptr<IHttpTransport> {
        if (scenario->next_exchange >= scenario->exchanges.size()) {
            return nullptr;
        }
        return std::make_unique<ScriptedTransport>(scenario->exchanges[scenario->next_exchange++]);
    });
    return client.get(request);
}

HttpRangeRequest make_request(std::string url = "http://example.test/media.bin",
                              std::uint64_t first = 0, std::uint64_t last = 3) {
    HttpRangeRequest request;
    request.url = std::move(url);
    request.first_byte = first;
    request.last_byte = last;
    request.timeouts.connect = 200ms;
    request.timeouts.read = 200ms;
    return request;
}

std::string partial_response(std::uint64_t first, std::uint64_t last, std::uint64_t total,
                             const std::string& body) {
    return "HTTP/1.1 206 Partial Content\r\n"
           "Content-Length: " +
           std::to_string(body.size()) +
           "\r\n"
           "Content-Range: bytes " +
           std::to_string(first) + '-' + std::to_string(last) + '/' + std::to_string(total) +
           "\r\n"
           "Connection: close\r\n\r\n" +
           body;
}

bool exchange_matches(const ScriptedExchange& exchange) {
    return exchange.actual_host == exchange.expected_host &&
           exchange.actual_port == exchange.expected_port && exchange.closed;
}

bool test_url_and_incremental_header_parser() {
    HttpUrl url;
    if (HttpUrl::parse("http://Example.COM:8080?token=1", url) != HttpUrlError::None ||
        url.host() != "example.com" || url.port() != 8080 || url.target() != "/?token=1" ||
        url.host_header() != "example.com:8080") {
        std::cerr << "absolute URL parsing failed\n";
        return false;
    }

    HttpUrl base;
    HttpUrl redirected;
    if (HttpUrl::parse("http://example.com/a/b/start?q=old", base) != HttpUrlError::None ||
        HttpUrl::resolve(base, "../media.bin?q=2", redirected) != HttpUrlError::None ||
        redirected.canonical() != "http://example.com/a/media.bin?q=2" ||
        HttpUrl::parse("https://example.com/file", url) != HttpUrlError::UnsupportedScheme) {
        std::cerr << "relative URL resolution or scheme rejection failed\n";
        return false;
    }

    HttpResponseParser parser(32U * 1024U);
    const std::string first = "HTTP/1.1 206 Partial Content\r\ncontent-L";
    const std::string second = "ength:\t4 \r\nContent-Range: bytes 2-5/8\r\n\r\ncdef";
    if (parser.consume(reinterpret_cast<const std::uint8_t*>(first.data()), first.size()) !=
            HttpResponseParseStatus::NeedMore ||
        parser.consume(reinterpret_cast<const std::uint8_t*>(second.data()), second.size()) !=
            HttpResponseParseStatus::Complete ||
        parser.response().status_code != 206 || parser.response().headers.size() != 2 ||
        parser.response().headers[0].name != "content-length" ||
        parser.response().headers[0].value != "4" ||
        std::string(parser.response().body_prefix.begin(), parser.response().body_prefix.end()) !=
            "cdef") {
        std::cerr << "incremental header parsing failed\n";
        return false;
    }

    HttpResponseParser too_small(16);
    const std::string oversized = "HTTP/1.1 206 Partial Content\r\nX: value\r\n\r\n";
    return too_small.consume(reinterpret_cast<const std::uint8_t*>(oversized.data()),
                             oversized.size()) == HttpResponseParseStatus::Error &&
           too_small.error() == HttpResponseParseError::HeaderTooLarge;
}

bool test_url_path_and_relative_resolution_boundaries() {
    struct ParseCase {
        const char* input;
        const char* target;
    };
    const ParseCase paths[] = {{"http://example.test/a//clip.bin", "/a//clip.bin"},
                               {"http://example.test/a///b/", "/a///b/"},
                               {"http://example.test/a/.", "/a/"},
                               {"http://example.test/a/b/..", "/a/"},
                               {"http://example.test/a//b/../clip", "/a//clip"},
                               {"http://example.test/%2e/%2E%2E/clip", "/%2e/%2E%2E/clip"}};
    for (const auto& test : paths) {
        HttpUrl url;
        if (HttpUrl::parse(test.input, url) != HttpUrlError::None || url.target() != test.target) {
            std::cerr << "wrong target for " << test.input << ": " << url.target() << '\n';
            return false;
        }
    }

    HttpUrl base;
    HttpUrl::parse("http://example.test/a/b?old=1", base);
    const ParseCase relatives[] = {
        {".", "/a/"},
        {"..", "/"},
        {"./", "/a/"},
        {"../", "/"},
        {"c/.", "/a/c/"},
        {"c/..", "/a/"},
        {"../clip", "/clip"},
        {"/a//clip", "/a//clip"},
        {"/clip?source=http://other.test/x", "/clip?source=http://other.test/x"},
        {"?source=http://other.test/x", "/a/b?source=http://other.test/x"},
        {"clip?source=http://other.test/x", "/a/clip?source=http://other.test/x"}};
    for (const auto& test : relatives) {
        HttpUrl url;
        if (HttpUrl::resolve(base, test.input, url) != HttpUrlError::None ||
            url.target() != test.target) {
            std::cerr << "wrong relative target for " << test.input << ": " << url.target() << '\n';
            return false;
        }
    }
    return true;
}

bool test_url_literal_and_encoding_validation() {
    const char* valid[] = {"http://[::1]/clip", "http://[2001:db8::1]:8080/clip",
                           "http://[1:2:3:4:5:6:7:8]/clip", "http://[::ffff:192.0.2.1]/clip",
                           "http://[1:2:3:4:5:6:192.0.2.1]/clip"};
    for (const auto* input : valid) {
        HttpUrl url;
        if (HttpUrl::parse(input, url) != HttpUrlError::None) {
            std::cerr << "valid IP literal rejected: " << input << '\n';
            return false;
        }
    }
    const char* invalid[] = {"http://[not-an-ip]/clip",
                             "http://[1234]/clip",
                             "http://[:::1]/clip",
                             "http://[1::2::3]/clip",
                             "http://[1:2:3:4:5:6:7:8::]/clip",
                             "http://[::ffff:999.0.0.1]/clip",
                             "http://[::ffff:192.0.02.1]/clip",
                             "http://[192.0.2.1::]/clip",
                             "http://[2001:db8:1:2:3:4:5]/clip",
                             "http://[::1%scope]/clip",
                             "http://example.test/%ZZ",
                             "http://example.test/%2",
                             "http://example.test/clip?q=%",
                             "1http://example.test/clip"};
    for (const auto* input : invalid) {
        HttpUrl url;
        if (HttpUrl::parse(input, url) != HttpUrlError::InvalidUrl) {
            std::cerr << "invalid URL accepted: " << input << '\n';
            return false;
        }
    }
    return true;
}

bool test_normal_206_and_request_shape() {
    auto scenario = std::make_shared<ScriptedScenario>();
    auto exchange = scripted_response({"HTTP/1.1 206 Partial Content\r\nContent-Len",
                                       "gth: 4\r\nContent-Range: bytes 2-5/8\r\n\r\ncd", "ef"});
    scenario->exchanges.push_back(exchange);

    const HttpRangeResult result =
        execute_script(scenario, make_request("http://example.test/media.bin?x=1", 2, 5));
    const std::string body(result.response.body.begin(), result.response.body.end());
    return result.error == HttpRangeError::None && result.http_status == 206 && body == "cdef" &&
           result.response.first_byte == 2 && result.response.last_byte == 5 &&
           result.response.total_size == 8 && exchange_matches(*exchange) &&
           exchange->request == "GET /media.bin?x=1 HTTP/1.1\r\n"
                                "Host: example.test\r\n"
                                "Range: bytes=2-5\r\n"
                                "Connection: close\r\n\r\n";
}

bool test_file_end_truncation() {
    auto scenario = std::make_shared<ScriptedScenario>();
    scenario->exchanges.push_back(scripted_response({partial_response(8, 9, 10, "ij")}));

    const HttpRangeResult result =
        execute_script(scenario, make_request("http://example.test/end", 8, 15));
    return result.error == HttpRangeError::None && result.response.first_byte == 8 &&
           result.response.last_byte == 9 && result.response.total_size == 10 &&
           std::string(result.response.body.begin(), result.response.body.end()) == "ij";
}

bool test_http_status_classification() {
    struct Case {
        int status;
        HttpRangeError expected;
    };
    const Case cases[] = {{200, HttpRangeError::RangeNotSupported},
                          {403, HttpRangeError::Forbidden},
                          {404, HttpRangeError::NotFound},
                          {416, HttpRangeError::RangeNotSatisfiable},
                          {500, HttpRangeError::UnexpectedHttpStatus}};

    for (const Case& test : cases) {
        auto scenario = std::make_shared<ScriptedScenario>();
        scenario->exchanges.push_back(
            scripted_response({"HTTP/1.1 " + std::to_string(test.status) +
                               " Result\r\nContent-Length: 5\r\n\r\nerror"}));
        const HttpRangeResult result = execute_script(scenario, make_request());
        if (result.error != test.expected || result.http_status != test.status ||
            !result.response.body.empty()) {
            std::cerr << "wrong classification for HTTP " << test.status << '\n';
            return false;
        }
    }
    return true;
}

HttpRangeError error_for_response(const std::string& response) {
    auto scenario = std::make_shared<ScriptedScenario>();
    scenario->exchanges.push_back(scripted_response({response}));
    return execute_script(scenario, make_request()).error;
}

bool test_strict_status_line_validation_at_every_split() {
    const std::string suffix = "\r\nContent-Length: 4\r\nContent-Range: bytes 0-3/4\r\n\r\ndone";
    const std::string invalid_lines[] = {"HTTP/1.1 206 OK\ninvalid-status-line",
                                         "HTTP/1.1 206 OK\rhidden",
                                         std::string("HTTP/1.1 206 OK") + '\0' + "hidden",
                                         "HTTP/1.1 206 OK\x7f",
                                         "HTTP/1.1 206",
                                         "HTTP/1.1 20X OK",
                                         "HTTP/1.1 2066 OK"};
    for (const auto& line : invalid_lines) {
        const std::string response = line + suffix;
        for (std::size_t split = 1; split < response.size(); ++split) {
            auto scenario = std::make_shared<ScriptedScenario>();
            scenario->exchanges.push_back(
                scripted_response({response.substr(0, split), response.substr(split)}));
            const auto result = execute_script(scenario, make_request());
            if (result.error != HttpRangeError::MalformedResponse ||
                !result.response.body.empty()) {
                std::cerr << "malformed status accepted at split " << split << '\n';
                return false;
            }
        }
    }
    return error_for_response("HTTP/1.1 206 " + suffix) == HttpRangeError::None &&
           error_for_response("HTTP/1.1 206 Fine\tReason" + suffix) == HttpRangeError::None;
}

bool test_header_and_body_failures() {
    const std::string missing_range = "HTTP/1.1 206 Partial Content\r\n"
                                      "Content-Length: 4\r\n\r\nabcd";
    const std::string conflict = "HTTP/1.1 206 Partial Content\r\n"
                                 "Content-Length: 4\r\nContent-Length: 5\r\n"
                                 "Content-Range: bytes 0-3/10\r\n\r\nabcd";
    const std::string wrong_range = "HTTP/1.1 206 Partial Content\r\n"
                                    "Content-Length: 4\r\n"
                                    "Content-Range: bytes 1-4/10\r\n\r\nabcd";
    const std::string non_terminal_short_range = "HTTP/1.1 206 Partial Content\r\n"
                                                 "Content-Length: 2\r\n"
                                                 "Content-Range: bytes 0-1/10\r\n\r\nab";
    const std::string chunked = "HTTP/1.1 206 Partial Content\r\n"
                                "Transfer-Encoding: chunked\r\n"
                                "Content-Length: 4\r\n"
                                "Content-Range: bytes 0-3/10\r\n\r\nabcd";
    const std::string short_body = "HTTP/1.1 206 Partial Content\r\n"
                                   "Content-Length: 4\r\n"
                                   "Content-Range: bytes 0-3/10\r\n\r\nab";
    const std::string malformed = "HTTP/1.1 206 Partial Content\n"
                                  "Content-Length: 4\n\nabcd";
    const std::string oversized =
        "HTTP/1.1 206 Partial Content\r\nX-Fill: " + std::string(33U * 1024U, 'x') + "\r\n\r\n";

    return error_for_response(missing_range) == HttpRangeError::MissingRequiredHeader &&
           error_for_response(conflict) == HttpRangeError::ConflictingHeader &&
           error_for_response(wrong_range) == HttpRangeError::ContentRangeMismatch &&
           error_for_response(non_terminal_short_range) == HttpRangeError::ContentRangeMismatch &&
           error_for_response(chunked) == HttpRangeError::UnsupportedTransferEncoding &&
           error_for_response(short_body) == HttpRangeError::ShortBody &&
           error_for_response(malformed) == HttpRangeError::MalformedResponse &&
           error_for_response(oversized) == HttpRangeError::HeaderTooLarge;
}

bool test_all_redirect_statuses() {
    const int statuses[] = {301, 302, 303, 307, 308};
    for (const int status : statuses) {
        auto scenario = std::make_shared<ScriptedScenario>();
        scenario->exchanges.push_back(
            scripted_response({"HTTP/1.1 " + std::to_string(status) +
                               " Redirect\r\nLocation: /final\r\nContent-Length: 0\r\n\r\n"}));
        scenario->exchanges.push_back(scripted_response({partial_response(0, 3, 4, "done")}));

        const HttpRangeResult result = execute_script(scenario, make_request());
        if (result.error != HttpRangeError::None || scenario->next_exchange != 2 ||
            scenario->exchanges[1]->request.find("GET /final HTTP/1.1") == std::string::npos) {
            std::cerr << "redirect status failed: " << status << '\n';
            return false;
        }
    }
    return true;
}

bool test_relative_and_cross_host_redirects() {
    auto scenario = std::make_shared<ScriptedScenario>();
    scenario->exchanges.push_back(
        scripted_response({"HTTP/1.1 302 Found\r\nLocation: ../next?x=1\r\n"
                           "Content-Length: 0\r\n\r\n"},
                          "a.test", 8080));
    scenario->exchanges.push_back(scripted_response({"HTTP/1.1 307 Temporary Redirect\r\n"
                                                     "Location: http://b.test:9090/final\r\n"
                                                     "Content-Length: 0\r\n\r\n"},
                                                    "a.test", 8080));
    scenario->exchanges.push_back(
        scripted_response({partial_response(0, 3, 4, "done")}, "b.test", 9090));

    const HttpRangeResult result =
        execute_script(scenario, make_request("http://a.test:8080/dir/start", 0, 3));
    return result.error == HttpRangeError::None &&
           result.response.effective_url == "http://b.test:9090/final" &&
           std::all_of(scenario->exchanges.begin(), scenario->exchanges.end(),
                       [](const std::shared_ptr<ScriptedExchange>& exchange) {
                           return exchange_matches(*exchange) &&
                                  exchange->request.find("Range: bytes=0-3") != std::string::npos;
                       }) &&
           scenario->exchanges[1]->request.find("GET /next?x=1 HTTP/1.1") != std::string::npos &&
           scenario->exchanges[2]->request.find("Host: b.test:9090") != std::string::npos;
}

bool test_redirect_loop_and_limit() {
    auto loop = std::make_shared<ScriptedScenario>();
    loop->exchanges.push_back(scripted_response({"HTTP/1.1 302 Found\r\nLocation: /again\r\n"
                                                 "Content-Length: 0\r\n\r\n"}));
    loop->exchanges.push_back(scripted_response({"HTTP/1.1 302 Found\r\nLocation: /media.bin\r\n"
                                                 "Content-Length: 0\r\n\r\n"}));
    if (execute_script(loop, make_request()).error != HttpRangeError::RedirectLoop) {
        return false;
    }

    auto limit = std::make_shared<ScriptedScenario>();
    for (int index = 1; index <= 4; ++index) {
        limit->exchanges.push_back(
            scripted_response({"HTTP/1.1 302 Found\r\nLocation: /hop" + std::to_string(index) +
                               "\r\nContent-Length: 0\r\n\r\n"}));
    }
    HttpRangeRequest request = make_request();
    request.max_redirects = 3;
    const HttpRangeResult result = execute_script(limit, request);
    if (result.error != HttpRangeError::RedirectLimitExceeded || limit->next_exchange != 4) {
        return false;
    }

    auto missing_location = std::make_shared<ScriptedScenario>();
    missing_location->exchanges.push_back(
        scripted_response({"HTTP/1.1 302 Found\r\nContent-Length: 0\r\n\r\n"}));
    if (execute_script(missing_location, make_request()).error != HttpRangeError::RedirectError) {
        return false;
    }

    auto unsupported_scheme = std::make_shared<ScriptedScenario>();
    unsupported_scheme->exchanges.push_back(
        scripted_response({"HTTP/1.1 302 Found\r\n"
                           "Location: https://example.test/final\r\n"
                           "Content-Length: 0\r\n\r\n"}));
    return execute_script(unsupported_scheme, make_request()).error ==
           HttpRangeError::UnsupportedScheme;
}

bool test_redirect_limit_is_a_hard_cap() {
    for (const std::size_t configured :
         {std::size_t{0}, std::size_t{1}, std::size_t{3}, std::size_t{4}, std::size_t{100}}) {
        const auto effective = std::min(configured, std::size_t{3});
        auto scenario = std::make_shared<ScriptedScenario>();
        for (int index = 1; index <= 4; ++index) {
            scenario->exchanges.push_back(
                scripted_response({"HTTP/1.1 302 Found\r\nLocation: /hop" + std::to_string(index) +
                                   "\r\nContent-Length: 0\r\n\r\n"}));
        }
        scenario->exchanges.push_back(scripted_response({partial_response(0, 3, 4, "done")}));
        auto request = make_request();
        request.max_redirects = configured;
        const auto result = execute_script(scenario, request);
        if (result.error != HttpRangeError::RedirectLimitExceeded ||
            scenario->next_exchange != effective + 1) {
            std::cerr << "redirect cap bypassed with " << configured << '\n';
            return false;
        }
    }

    auto exactly_three = std::make_shared<ScriptedScenario>();
    for (int index = 1; index <= 3; ++index) {
        exactly_three->exchanges.push_back(
            scripted_response({"HTTP/1.1 302 Found\r\nLocation: /hop" + std::to_string(index) +
                               "\r\nContent-Length: 0\r\n\r\n"}));
    }
    exactly_three->exchanges.push_back(scripted_response({partial_response(0, 3, 4, "done")}));
    return execute_script(exactly_three, make_request()).error == HttpRangeError::None &&
           exactly_three->next_exchange == 4;
}

bool test_redirect_with_url_in_query() {
    auto scenario = std::make_shared<ScriptedScenario>();
    scenario->exchanges.push_back(
        scripted_response({"HTTP/1.1 302 Found\r\nLocation: /clip?source=http://other.test/x\r\n"
                           "Content-Length: 0\r\n\r\n"}));
    auto final = scripted_response({partial_response(0, 3, 4, "done")});
    scenario->exchanges.push_back(final);
    const auto result = execute_script(scenario, make_request());
    return result.error == HttpRangeError::None &&
           final->request.find("GET /clip?source=http://other.test/x HTTP/1.1\r\n") == 0 &&
           final->actual_host == "example.test";
}

bool test_timeout_and_request_validation() {
    auto connect_timeout = std::make_shared<ScriptedScenario>();
    auto connect_exchange = std::make_shared<ScriptedExchange>();
    connect_exchange->connect_status = HttpTransportStatus::Timeout;
    connect_timeout->exchanges.push_back(connect_exchange);
    if (execute_script(connect_timeout, make_request()).error != HttpRangeError::ConnectTimeout) {
        return false;
    }

    auto read_timeout = std::make_shared<ScriptedScenario>();
    auto read_exchange = std::make_shared<ScriptedExchange>();
    read_exchange->reads.push_back({HttpTransportStatus::Timeout, {}, {}});
    read_timeout->exchanges.push_back(read_exchange);
    if (execute_script(read_timeout, make_request()).error != HttpRangeError::ReadTimeout) {
        return false;
    }

    auto total_timeout = std::make_shared<ScriptedScenario>();
    auto slow_connect = std::make_shared<ScriptedExchange>();
    slow_connect->connect_delay = 20ms;
    total_timeout->exchanges.push_back(slow_connect);
    HttpRangeRequest total_request = make_request();
    total_request.timeouts.total = 5ms;
    if (execute_script(total_timeout, total_request).error != HttpRangeError::TotalTimeout) {
        return false;
    }

    auto unused = std::make_shared<ScriptedScenario>();
    HttpRangeRequest invalid_range = make_request();
    invalid_range.first_byte = 4;
    invalid_range.last_byte = 3;
    if (execute_script(unused, invalid_range).error != HttpRangeError::InvalidRequest) {
        return false;
    }

    HttpRangeRequest https = make_request("https://example.test/media");
    return execute_script(unused, https).error == HttpRangeError::UnsupportedScheme;
}

bool test_same_client_rejects_concurrent_request() {
    auto scenario = std::make_shared<ScriptedScenario>();
    auto exchange = scripted_response({partial_response(0, 3, 4, "done")});
    std::atomic<bool> connect_entered{false};
    exchange->connect_entered = &connect_entered;
    exchange->connect_delay = 50ms;
    scenario->exchanges.push_back(exchange);

    HttpRangeClient client([scenario]() -> std::unique_ptr<IHttpTransport> {
        if (scenario->next_exchange >= scenario->exchanges.size()) {
            return nullptr;
        }
        return std::make_unique<ScriptedTransport>(scenario->exchanges[scenario->next_exchange++]);
    });

    auto first = std::async(std::launch::async, [&client]() { return client.get(make_request()); });
    const auto wait_deadline = std::chrono::steady_clock::now() + 1s;
    while (!connect_entered.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < wait_deadline) {
        std::this_thread::yield();
    }
    if (!connect_entered.load(std::memory_order_acquire)) {
        first.wait();
        return false;
    }

    const HttpRangeResult second = client.get(make_request());
    const HttpRangeResult first_result = first.get();
    return second.error == HttpRangeError::ConcurrentRequestNotAllowed &&
           first_result.error == HttpRangeError::None;
}

bool test_final_response_checks_total_deadline() {
    auto scenario = std::make_shared<ScriptedScenario>();
    auto exchange = scripted_response({partial_response(0, 3, 4, "done")});
    exchange->reads.front().delay = 20ms;
    scenario->exchanges.push_back(exchange);
    auto request = make_request();
    request.timeouts.total = 5ms;
    const auto result = execute_script(scenario, request);
    return result.error == HttpRangeError::TotalTimeout && result.response.body.empty() &&
           exchange->closed;
}

bool test_real_loopback_segmented_response() {
    std::atomic<bool> request_ok{false};
    miniav::test::LoopbackHttpServer server(
        [&request_ok](const std::string& request, std::size_t) {
            request_ok.store(request.find("GET /media HTTP/1.1\r\n") != std::string::npos &&
                                 request.find("Range: bytes=2-5\r\n") != std::string::npos,
                             std::memory_order_release);
            return miniav::test::LoopbackHttpReply{
                {{"HTTP/1.1 206 Partial Content\r\nContent-Len", 0ms},
                 {"gth: 4\r\nContent-Range: bytes 2-5/8\r\n\r\ncd", 2ms},
                 {"ef", 2ms}}};
        },
        1);
    if (!server.valid()) {
        std::cerr << server.error() << '\n';
        return false;
    }

    HttpRangeClient client;
    HttpRangeRequest request =
        make_request("http://127.0.0.1:" + std::to_string(server.port()) + "/media", 2, 5);
    request.timeouts.connect = 1s;
    request.timeouts.read = 1s;
    const HttpRangeResult result = client.get(request);
    if (result.error != HttpRangeError::None) {
        std::cerr << "loopback segmented result: " << http_range_error_name(result.error)
                  << ", transport=" << result.transport_error.value() << ' '
                  << result.transport_error.message() << '\n';
    }
    return result.error == HttpRangeError::None &&
           std::string(result.response.body.begin(), result.response.body.end()) == "cdef" &&
           request_ok.load(std::memory_order_acquire);
}

bool test_real_loopback_redirect() {
    std::atomic<bool> target_request_ok{false};
    miniav::test::LoopbackHttpServer target(
        [&target_request_ok](const std::string& request, std::size_t) {
            target_request_ok.store(request.find("GET /final HTTP/1.1\r\n") != std::string::npos &&
                                        request.find("Range: bytes=0-3\r\n") != std::string::npos,
                                    std::memory_order_release);
            return miniav::test::LoopbackHttpReply{{{partial_response(0, 3, 4, "done"), 0ms}}};
        },
        1);
    if (!target.valid()) {
        return false;
    }

    const std::string location = "http://localhost:" + std::to_string(target.port()) + "/final";
    miniav::test::LoopbackHttpServer redirect(
        [&location](const std::string&, std::size_t) {
            return miniav::test::LoopbackHttpReply{
                {{"HTTP/1.1 302 Found\r\nLocation: " + location + "\r\nContent-Length: 0\r\n\r\n",
                  0ms}}};
        },
        1);
    if (!redirect.valid()) {
        return false;
    }

    HttpRangeClient client;
    HttpRangeRequest request =
        make_request("http://127.0.0.1:" + std::to_string(redirect.port()) + "/start");
    request.timeouts.connect = 1s;
    request.timeouts.read = 1s;
    const HttpRangeResult result = client.get(request);
    if (result.error != HttpRangeError::None) {
        std::cerr << "loopback redirect result: " << http_range_error_name(result.error)
                  << ", transport=" << result.transport_error.value() << ' '
                  << result.transport_error.message() << '\n';
    }
    return result.error == HttpRangeError::None &&
           target_request_ok.load(std::memory_order_acquire) &&
           result.response.effective_url == location;
}

bool test_real_loopback_read_idle_timeout() {
    miniav::test::LoopbackHttpServer server(
        [](const std::string&, std::size_t) {
            return miniav::test::LoopbackHttpReply{{{partial_response(0, 3, 4, "late"), 150ms}}};
        },
        1);
    if (!server.valid()) {
        return false;
    }

    HttpRangeClient client;
    HttpRangeRequest request =
        make_request("http://127.0.0.1:" + std::to_string(server.port()) + "/slow");
    request.timeouts.connect = 1s;
    request.timeouts.read = 30ms;
    const HttpRangeResult result = client.get(request);
    if (result.error != HttpRangeError::ReadTimeout) {
        std::cerr << "loopback timeout result: " << http_range_error_name(result.error)
                  << ", transport=" << result.transport_error.value() << ' '
                  << result.transport_error.message() << '\n';
    }
    return result.error == HttpRangeError::ReadTimeout;
}

bool test_real_loopback_total_deadline() {
    miniav::test::LoopbackHttpServer server(
        [](const std::string&, std::size_t) {
            return miniav::test::LoopbackHttpReply{
                {{"HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n"
                  "Content-Range: bytes 0-3/4\r\n\r\nd",
                  0ms},
                 {"o", 80ms},
                 {"n", 80ms},
                 {"e", 80ms}}};
        },
        1);
    if (!server.valid()) {
        return false;
    }
    auto request = make_request("http://localhost:" + std::to_string(server.port()) + "/slow");
    request.timeouts.connect = 1s;
    request.timeouts.read = 1s;
    request.timeouts.total = 120ms;
    HttpRangeClient client;
    const auto start = std::chrono::steady_clock::now();
    const auto result = client.get(request);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    std::cout << "loopback total timeout elapsed_ms="
              << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << '\n';
    return result.error == HttpRangeError::TotalTimeout && elapsed < 1s &&
           result.response.body.empty();
}

bool test_real_transport_hostname_and_invalid_arguments() {
    WinsockTcpTransport transport;
    const auto zero_timeout = transport.connect("localhost", 80, 0ms);
    return zero_timeout.status == HttpTransportStatus::Timeout &&
           transport.connect("", 80, 100ms).status == HttpTransportStatus::Error;
}

} // namespace

int main() {
    const miniav::test::TestCase tests[] = {
        {"URL and incremental header parser", test_url_and_incremental_header_parser},
        {"URL path and relative resolution boundaries",
         test_url_path_and_relative_resolution_boundaries},
        {"URL literal and encoding validation", test_url_literal_and_encoding_validation},
        {"normal 206 and request shape", test_normal_206_and_request_shape},
        {"file-end range truncation", test_file_end_truncation},
        {"HTTP status classification", test_http_status_classification},
        {"header and body failures", test_header_and_body_failures},
        {"strict status line at every split", test_strict_status_line_validation_at_every_split},
        {"all redirect statuses", test_all_redirect_statuses},
        {"relative and cross-host redirects", test_relative_and_cross_host_redirects},
        {"redirect loop and limit", test_redirect_loop_and_limit},
        {"redirect hard cap", test_redirect_limit_is_a_hard_cap},
        {"redirect URL in query", test_redirect_with_url_in_query},
        {"timeouts and request validation", test_timeout_and_request_validation},
        {"same client rejects concurrent request", test_same_client_rejects_concurrent_request},
        {"final response checks total deadline", test_final_response_checks_total_deadline},
        {"real loopback segmented response", test_real_loopback_segmented_response},
        {"real loopback redirect", test_real_loopback_redirect},
        {"real loopback read idle timeout", test_real_loopback_read_idle_timeout},
        {"real loopback total deadline", test_real_loopback_total_deadline},
        {"real transport timeout arguments", test_real_transport_hostname_and_invalid_arguments}};

    return miniav::test::run_test_cases("HttpRangeClient", tests);
}
