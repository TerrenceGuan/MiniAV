#include "Media/DataSource/HttpDataSource.h"
#include "Tests/Support/LoopbackHttpServer.h"
#include "Tests/Support/TestRunner.h"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>
#include <windows.h>

namespace {
enum class Fault { Server500, ShortBody, Reset };

HttpDataSourceConfig config() {
    HttpDataSourceConfig value;
    value.ring = {16, 12, 4};
    value.chunk_bytes = 4;
    value.download_workers = 1;
    return value;
}

std::string partial(std::size_t first, const std::string& body, std::size_t declared,
                    std::size_t total) {
    return "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes " +
           std::to_string(first) + "-" + std::to_string(first + declared - 1) +
           "/" + std::to_string(total) + "\r\nContent-Length: " +
           std::to_string(declared) + "\r\nConnection: close\r\n\r\n" + body;
}

bool run_fault(Fault fault) {
    const std::string content = "abcdefgh";
    const std::string first_range = "Range: bytes=0-3";
    const std::string second_range = "Range: bytes=4-7";
    std::mutex mutex;
    std::vector<std::string> requests;
    miniav::test::LoopbackHttpServer server(
        [&](const std::string& request, std::size_t index) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                requests.push_back(request);
            }
            miniav::test::LoopbackHttpReply reply;
            if (fault == Fault::Server500 && index == 0) {
                reply.chunks.push_back({"HTTP/1.1 500 Internal Server Error\r\n"
                                        "Content-Length: 0\r\nConnection: close\r\n\r\n"});
            } else if (fault != Fault::Server500 && index == 1) {
                reply.chunks.push_back(
                    {partial(4, fault == Fault::ShortBody ? "e" : "ef", 4, 8)});
                reply.reset_after_send = fault == Fault::Reset;
            } else {
                const std::size_t offset =
                    fault == Fault::Server500 ? (index == 2 ? 4 : 0) :
                                                (index == 0 ? 0 : 4);
                reply.chunks.push_back({partial(offset, content.substr(offset, 4), 4, 8)});
            }
            return reply;
        }, 3);
    if (!server.valid())
        return false;
    HttpDataSource source(config());
    const std::string url = "http://127.0.0.1:" + std::to_string(server.port()) + "/video";
    const auto opened = source.open(url);
    if (opened.status != DataSourceOperationStatus::Success) {
        const auto failure = source.last_failure();
        std::cerr << "loopback open failed error=" << http_range_error_name(failure.error)
                  << " status=" << failure.http_status
                  << " system=" << failure.system_error.value() << '\n';
        return false;
    }
    std::string received;
    std::uint8_t bytes[3]{};
    for (;;) {
        const auto result = source.read(bytes, sizeof(bytes));
        if (result.status == DataSourceReadStatus::Eof)
            break;
        if (result.status != DataSourceReadStatus::Data || result.bytes_read == 0) {
            const auto failure = source.last_failure();
            std::cerr << "loopback read failed error=" << http_range_error_name(failure.error)
                      << " status=" << failure.http_status
                      << " system=" << failure.system_error.value()
                      << " attempts=" << failure.attempts << '\n';
            return false;
        }
        received.append(reinterpret_cast<const char*>(bytes), result.bytes_read);
    }
    const auto stats = source.scheduler_stats();
    const auto ring = source.ring_stats();
    std::lock_guard<std::mutex> lock(mutex);
    const bool ranges =
        requests.size() == 3 &&
        requests[0].find(first_range) != std::string::npos &&
        requests[1].find(fault == Fault::Server500 ? first_range : second_range) !=
            std::string::npos &&
        requests[2].find(second_range) != std::string::npos;
    std::cout << "[ LOOPBACK RETRY ] fault=" << static_cast<int>(fault)
              << " requests=" << requests.size()
              << " issued=" << stats.issued
              << " retryable_failures=" << stats.retryable_failures
              << " committed=" << stats.committed
              << " ring_peak=" << ring.peak_resident_bytes
              << " body_peak=" << stats.reserved_body_peak << '\n';
    return received == content && ranges && stats.issued == 3 &&
           stats.retry_attempts == 1 && stats.retryable_failures == 1 &&
           stats.committed == 2 && stats.reserved_body_peak <= 4 &&
           stats.slots_peak <= 1 && ring.peak_resident_bytes <= 16;
}

bool server_500_recovers() { return run_fault(Fault::Server500); }
bool short_body_recovers() { return run_fault(Fault::ShortBody); }
bool connection_reset_recovers() { return run_fault(Fault::Reset); }

bool repeated_retry_releases_handles() {
    DWORD before = 0;
    DWORD immediate = 0;
    DWORD after = 0;
    if (!GetProcessHandleCount(GetCurrentProcess(), &before))
        return false;
    {
        miniav::test::LoopbackHttpServer server(
            [](const std::string& request, std::size_t index) {
                miniav::test::LoopbackHttpReply reply;
                if (request.find("Range: bytes=0-3") == std::string::npos)
                    return reply;
                if (index % 2 == 0)
                    reply.chunks.push_back({"HTTP/1.1 500 Internal Server Error\r\n"
                                            "Content-Length: 0\r\nConnection: close\r\n\r\n"});
                else
                    reply.chunks.push_back({partial(0, "abcd", 4, 4)});
                return reply;
            }, 40);
        if (!server.valid())
            return false;
        const std::string url =
            "http://127.0.0.1:" + std::to_string(server.port()) + "/video";
        for (int i = 0; i < 20; ++i) {
            HttpDataSource source(config());
            if (source.open(url).status != DataSourceOperationStatus::Success)
                return false;
            std::uint8_t bytes[4]{};
            const auto data = source.read(bytes, 4);
            const auto end = source.read(bytes, 4);
            if (data.status != DataSourceReadStatus::Data || data.bytes_read != 4 ||
                end.status != DataSourceReadStatus::Eof ||
                source.scheduler_stats().issued != 2)
                return false;
        }
    }
    if (!GetProcessHandleCount(GetCurrentProcess(), &immediate))
        return false;
    // WinHTTP 异步关闭后的系统空闲回收观测；不参与产品取消实现。
    for (int seconds = 10; seconds <= 70; seconds += 10) {
        Sleep(10000);
        if (!GetProcessHandleCount(GetCurrentProcess(), &after))
            return false;
        std::cout << "[ RETRY HANDLE IDLE ] seconds=" << seconds
                  << " handles=" << after << '\n';
    }
    std::cout << "[ RETRY HANDLES ] cycles=20 before=" << before
              << " immediate=" << immediate << " settled=" << after
              << " settled_delta=" << static_cast<long long>(after) - before << '\n';
    return after <= before + 8;
}
}

int main() {
    const miniav::test::TestCase tests[] = {
        {"server_500_recovers", server_500_recovers},
        {"short_body_recovers", short_body_recovers},
        {"connection_reset_recovers", connection_reset_recovers},
        {"repeated_retry_releases_handles", repeated_retry_releases_handles}};
    return miniav::test::run_test_cases("http_retry_loopback", tests);
}
