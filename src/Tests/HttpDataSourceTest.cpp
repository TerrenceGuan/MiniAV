#include "Media/DataSource/HttpDataSource.h"
#include "Tests/Support/FakeRangeService.h"
#include "Tests/Support/LoopbackHttpServer.h"
#include "Tests/Support/TestRunner.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {
HttpDataSourceConfig config(std::size_t workers = 2) {
    HttpDataSourceConfig value;
    value.ring = {16, 12, 4};
    value.chunk_bytes = 4;
    value.download_workers = workers;
    return value;
}

std::shared_ptr<miniav::test::FakeRangeService> service(std::size_t bytes) {
    auto value = std::make_shared<miniav::test::FakeRangeService>();
    value->bytes.resize(bytes);
    value->chunk_bytes = 4;
    for (std::size_t i = 0; i < bytes; ++i)
        value->bytes[i] = static_cast<std::uint8_t>(i % 251);
    return value;
}

bool read_all(HttpDataSource& source, std::vector<std::uint8_t>& bytes) {
    std::uint8_t buffer[3]{};
    for (;;) {
        const auto read = source.read(buffer, sizeof(buffer));
        if (read.status == DataSourceReadStatus::Eof)
            return true;
        if (read.status != DataSourceReadStatus::Data || read.bytes_read == 0)
            return false;
        bytes.insert(bytes.end(), buffer, buffer + read.bytes_read);
    }
}

bool full_read_and_contract() {
    auto fake = service(43);
    HttpDataSource source(config(), miniav::test::fake_range_factory(fake));
    std::uint8_t byte = 0;
    if (source.read(&byte, 1).error != std::errc::bad_file_descriptor ||
        source.size().status != DataSourceSizeStatus::Error ||
        source.open("http://example.test/video").status != DataSourceOperationStatus::Success ||
        source.size().bytes != 43 ||
        source.read(nullptr, 0).status != DataSourceReadStatus::Data ||
        source.read(nullptr, 1).error != std::errc::invalid_argument ||
        source.seek(0, SeekOrigin::Begin).error != std::errc::operation_not_supported)
        return false;
    std::vector<std::uint8_t> received;
    if (!read_all(source, received) || received != fake->bytes ||
        source.read(&byte, 1).status != DataSourceReadStatus::Eof)
        return false;
    const auto ring = source.ring_stats();
    const auto scheduler = source.scheduler_stats();
    std::cout << "[ BUDGET ] C=16 S=4 W=2 ring=" << ring.peak_resident_bytes
              << " unread=" << ring.peak_unread_bytes
              << " body=" << scheduler.reserved_body_peak
              << " entries=" << scheduler.entries_peak
              << " gets=" << scheduler.active_gets_peak << '\n';
    return ring.peak_resident_bytes <= 16 && ring.peak_unread_bytes <= 16 &&
           scheduler.reserved_body_peak <= 8 && scheduler.entries_peak <= 8 &&
           scheduler.committed == 11 && scheduler.issued == 11;
}

bool watermarks_stop_and_resume() {
    auto fake = service(40);
    HttpDataSource source(config(1), miniav::test::fake_range_factory(fake));
    if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success)
        return false;
    bool at_high = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
        if (source.ring_stats().producer_waiters == 1) { at_high = true; break; }
        std::this_thread::yield();
    }
    if (!at_high || source.scheduler_stats().issued != 3)
        return false;
    std::uint8_t output[4];
    if (source.read(output, 4).status != DataSourceReadStatus::Data ||
        !source.ring_stats().production_paused || source.scheduler_stats().issued != 3)
        return false;
    if (source.read(output, 4).status != DataSourceReadStatus::Data ||
        source.ring_stats().production_paused || !fake->wait_requests(4))
        return false;
    std::cout << "[ WATERMARK ] H=12 L=4 issued_at_high=3 resumed=4\n";
    source.cancel();
    return true;
}

bool failures_and_cancel() {
    {
        auto fake = service(12);
        fake->fail_404.insert(2);
        HttpDataSource source(config(1), miniav::test::fake_range_factory(fake));
        if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success)
            return false;
        std::uint8_t bytes[4];
        DataSourceReadResult result;
        std::size_t delivered = 0;
        for (;;) {
            result = source.read(bytes, 4);
            if (result.status != DataSourceReadStatus::Data)
                break;
            delivered += result.bytes_read;
        }
        const auto failure = source.last_failure();
        if (result.status != DataSourceReadStatus::Error || delivered != 8 ||
            failure.error != HttpRangeError::NotFound || failure.http_status != 404 ||
            failure.number != 2 || source.size().bytes != 12)
            return false;
    }
    {
        auto fake = service(20);
        fake->blocked.insert(1);
        HttpDataSource source(config(1), miniav::test::fake_range_factory(fake));
        if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success ||
            !fake->wait_requests(2))
            return false;
        std::uint8_t bytes[4];
        if (source.read(bytes, 4).status != DataSourceReadStatus::Data)
            return false;
        DataSourceReadResult waiting;
        std::thread reader([&] { waiting = source.read(bytes, 4); });
        bool entered = false;
        for (int i = 0; i < 100000; ++i) {
            if (source.ring_stats().read_waiters == 1) { entered = true; break; }
            std::this_thread::yield();
        }
        source.cancel();
        reader.join();
        if (!entered || waiting.status != DataSourceReadStatus::Cancelled ||
            source.size().status != DataSourceSizeStatus::Cancelled)
            return false;
    }
    return true;
}

bool open_and_timeout_errors() {
    {
        auto fake = service(0);
        HttpDataSource source(config(1), miniav::test::fake_range_factory(fake));
        const auto opened = source.open("http://example.test/empty");
        if (opened.status != DataSourceOperationStatus::Error ||
            source.last_failure().error != HttpRangeError::RangeNotSatisfiable ||
            source.last_failure().http_status != 416 ||
            source.read(nullptr, 0).error != std::errc::bad_file_descriptor)
            return false;
    }
    {
        auto fake = service(12);
        fake->fail_timeout.insert(1);
        HttpDataSource source(config(1), miniav::test::fake_range_factory(fake));
        if (source.open("http://example.test/timeout").status !=
            DataSourceOperationStatus::Success)
            return false;
        std::uint8_t bytes[4];
        if (source.read(bytes, 4).status != DataSourceReadStatus::Data)
            return false;
        const auto result = source.read(bytes, 4);
        if (result.status != DataSourceReadStatus::Error ||
            result.error != std::errc::timed_out ||
            source.last_failure().error != HttpRangeError::ReadTimeout ||
            source.scheduler_stats().issued != 2)
            return false;
    }
    {
        bool rejected = false;
        auto bad = config();
        bad.timeouts.total = std::chrono::milliseconds(1);
        try { HttpDataSource source(bad); }
        catch (const std::invalid_argument&) { rejected = true; }
        if (!rejected) return false;
    }
    return true;
}

bool loopback_winhttp() {
    const std::string content = "abcdefghij";
    miniav::test::LoopbackHttpServer server(
        [&](const std::string& request, std::size_t) {
            const auto start = request.find("Range: bytes=");
            if (start == std::string::npos)
                return miniav::test::LoopbackHttpReply{};
            const auto first_start = start + std::string("Range: bytes=").size();
            const auto first_end = request.find('-', first_start);
            const auto last_end = request.find("\r\n", first_end);
            const auto first = std::stoull(request.substr(first_start, first_end - first_start));
            const auto wanted_last = std::stoull(request.substr(first_end + 1,
                                                               last_end - first_end - 1));
            const auto last = std::min<std::uint64_t>(wanted_last, content.size() - 1);
            const auto body = content.substr(first, last - first + 1);
            const auto reply = "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes " +
                               std::to_string(first) + "-" + std::to_string(last) + "/" +
                               std::to_string(content.size()) + "\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            return miniav::test::LoopbackHttpReply{{{reply, std::chrono::milliseconds(0)}}};
        }, 3);
    if (!server.valid())
        return false;
    HttpDataSource source(config());
    const auto url = "http://127.0.0.1:" + std::to_string(server.port()) + "/video";
    const auto opened = source.open(url);
    if (opened.status != DataSourceOperationStatus::Success) {
        const auto failure = source.last_failure();
        std::cerr << "loopback open error=" << static_cast<int>(failure.error)
                  << " http=" << failure.http_status << " system="
                  << failure.system_error.message() << " server=" << server.error() << '\n';
        return false;
    }
    std::vector<std::uint8_t> received;
    const bool completed = read_all(source, received);
    if (!completed || std::string(received.begin(), received.end()) != content) {
        const auto failure = source.last_failure();
        std::cerr << "loopback read bytes=" << received.size() << " error="
                  << static_cast<int>(failure.error) << " http=" << failure.http_status
                  << " system=" << failure.system_error.message() << '\n';
        return false;
    }
    return true;
}

bool concurrent_loopback_requests() {
    const std::string content = "abcdefghijkl";
    struct Gate {
        std::mutex mutex;
        std::condition_variable changed;
        std::size_t entered = 0;
        bool release = false;
    } gate;
    miniav::test::LoopbackHttpServer server(
        [&](const std::string& request, std::size_t) {
            const auto start = request.find("Range: bytes=") + std::string("Range: bytes=").size();
            const auto dash = request.find('-', start);
            const auto first = std::stoull(request.substr(start, dash - start));
            const auto last = first + 3;
            if (first > 0) {
                std::unique_lock<std::mutex> lock(gate.mutex);
                ++gate.entered;
                gate.changed.notify_all();
                gate.changed.wait(lock, [&] { return gate.release; });
            }
            const auto body = content.substr(first, 4);
            const auto reply = "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes " +
                               std::to_string(first) + "-" + std::to_string(last) + "/12\r\n"
                               "Content-Length: 4\r\nConnection: close\r\n\r\n" + body;
            return miniav::test::LoopbackHttpReply{{{reply, std::chrono::milliseconds(0)}}};
        }, 3, true);
    if (!server.valid())
        return false;
    HttpDataSource source(config());
    const auto url = "http://127.0.0.1:" + std::to_string(server.port()) + "/video";
    if (source.open(url).status != DataSourceOperationStatus::Success)
        return false;
    bool two_entered = false;
    {
        std::unique_lock<std::mutex> lock(gate.mutex);
        two_entered = gate.changed.wait_for(lock, std::chrono::seconds(3),
                                             [&] { return gate.entered == 2; });
    }
    const bool bounded = two_entered && source.ring_stats().end == 4 &&
                         source.scheduler_stats().active_gets_peak == 2;
    {
        std::lock_guard<std::mutex> lock(gate.mutex);
        gate.release = true;
    }
    gate.changed.notify_all();
    if (!bounded)
        return false;
    std::vector<std::uint8_t> received;
    return read_all(source, received) &&
           std::string(received.begin(), received.end()) == content;
}
}

int main() {
    const miniav::test::TestCase tests[] = {
        {"full_read_and_contract", full_read_and_contract},
        {"watermarks_stop_and_resume", watermarks_stop_and_resume},
        {"failures_and_cancel", failures_and_cancel},
        {"open_and_timeout_errors", open_and_timeout_errors},
        {"loopback_winhttp", loopback_winhttp},
        {"concurrent_loopback_requests", concurrent_loopback_requests}};
    return miniav::test::run_test_cases("http_data_source", tests);
}
