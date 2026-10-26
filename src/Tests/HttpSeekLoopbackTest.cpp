#include "Media/DataSource/HttpDataSource.h"
#include "Tests/Support/LoopbackHttpServer.h"
#include "Tests/Support/TestRunner.h"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

namespace {
bool real_winhttp_seek_and_hit() {
    const std::string content = "abcdefghijklmnopqrstuvwx";
    std::mutex mutex;
    std::vector<std::string> requests;
    miniav::test::LoopbackHttpServer server(
        [&](const std::string& request, std::size_t) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                requests.push_back(request);
            }
            miniav::test::LoopbackHttpReply reply;
            const auto marker = request.find("Range: bytes=");
            if (marker == std::string::npos) {
                reply.chunks.push_back({"HTTP/1.1 400 Bad Request\r\n"
                                        "Content-Length: 0\r\nConnection: close\r\n\r\n"});
                return reply;
            }
            const auto first_begin = marker + std::string("Range: bytes=").size();
            const auto dash = request.find('-', first_begin);
            const auto end = request.find("\r\n", dash);
            const auto first = static_cast<std::size_t>(
                std::stoull(request.substr(first_begin, dash - first_begin)));
            const auto requested_last = static_cast<std::size_t>(
                std::stoull(request.substr(dash + 1, end - dash - 1)));
            if (first >= content.size() || requested_last < first) {
                reply.chunks.push_back({"HTTP/1.1 416 Range Not Satisfiable\r\n"
                                        "Content-Length: 0\r\nConnection: close\r\n\r\n"});
                return reply;
            }
            const auto last = std::min(requested_last, content.size() - 1);
            const auto body = content.substr(first, last - first + 1);
            reply.chunks.push_back({"HTTP/1.1 206 Partial Content\r\n"
                "Content-Range: bytes " + std::to_string(first) + "-" +
                std::to_string(last) + "/" + std::to_string(content.size()) +
                "\r\nContent-Length: " + std::to_string(body.size()) +
                "\r\nConnection: close\r\n\r\n" + body});
            return reply;
        }, 20, true);
    if (!server.valid())
        return false;
    HttpDataSourceConfig config;
    config.ring = {8, 6, 2};
    config.chunk_bytes = 4;
    config.download_workers = 1;
    HttpDataSource source(config);
    const auto url = "http://127.0.0.1:" + std::to_string(server.port()) + "/video";
    if (source.open(url).status != DataSourceOperationStatus::Success) {
        std::cerr << "open failed: " << http_range_error_name(source.last_failure().error)
                  << " server=" << server.error() << '\n';
        return false;
    }
    if (source.seek(21, SeekOrigin::Begin).status != DataSourceOperationStatus::Success)
        return false;
    std::uint8_t output[3]{};
    const auto read = source.read(output, sizeof(output));
    if (read.status != DataSourceReadStatus::Data || read.bytes_read != 3 ||
        std::string(output, output + 3) != "vwx")
        return false;
    const auto issued = source.scheduler_stats().issued;
    if (source.seek(20, SeekOrigin::Begin).status != DataSourceOperationStatus::Success ||
        source.read(output, 1).status != DataSourceReadStatus::Data ||
        output[0] != 'u')
        return false;
    const auto stats = source.scheduler_stats();
    const auto ring = source.ring_stats();
    std::lock_guard<std::mutex> lock(mutex);
    const auto count_range = [&](const std::string& wanted) {
        return std::count_if(requests.begin(), requests.end(), [&](const auto& request) {
            return request.find(wanted) != std::string::npos;
        });
    };
    std::cout << "[ SEEK WINHTTP ] requests=" << requests.size()
              << " range20=" << count_range("Range: bytes=20-23")
              << " issued=" << stats.issued
              << " hits=" << stats.cache_hit_seeks
              << " avoided_bytes=" << stats.avoided_download_bytes
              << " ring_peak=" << ring.peak_resident_bytes << '\n';
    return count_range("Range: bytes=20-23") == 1 &&
           stats.issued == issued && stats.cache_hit_seeks == 1 &&
           stats.avoided_requests == 1 && stats.avoided_download_bytes == 4 &&
           ring.peak_resident_bytes <= 8 && stats.reserved_body_peak <= 4 &&
           stats.failed == 0;
}
} // namespace

int main() {
    const miniav::test::TestCase cases[] = {
        {"real WinHTTP seek and cache hit", real_winhttp_seek_and_hit},
    };
    return miniav::test::run_test_cases("http_seek_loopback", cases);
}
