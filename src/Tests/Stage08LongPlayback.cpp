#include "Player/AsyncPlayerController.h"
#include "Tests/Support/LoopbackHttpServer.h"
#include "Tests/Support/TestPipeline.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <thread>

namespace {
using clock_type = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct Pace {
    struct Snapshot {
        clock_type::time_point start{};
        std::uint64_t scheduled = 0;
    };
    std::mutex mutex;
    std::condition_variable changed;
    clock_type::time_point start{};
    std::uint64_t scheduled = 0;
    bool stopped = false;
    double bytes_per_second = 1.0;

    void send_after(std::size_t bytes) {
        std::unique_lock<std::mutex> lock(mutex);
        if (start == clock_type::time_point{})
            start = clock_type::now();
        scheduled += bytes;
        const auto target = start + std::chrono::duration_cast<clock_type::duration>(
            std::chrono::duration<double>(scheduled / bytes_per_second));
        changed.wait_until(lock, target, [&] { return stopped; });
    }
    void stop() {
        std::lock_guard<std::mutex> lock(mutex);
        stopped = true;
        changed.notify_all();
    }
    Snapshot snapshot() {
        std::lock_guard<std::mutex> lock(mutex);
        return {start, scheduled};
    }
};

bool run(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    const std::string media(std::istreambuf_iterator<char>{file}, {});
    if (media.empty()) {
        std::cerr << "media unreadable\n";
        return false;
    }
    constexpr double duration_seconds = 602.0;
    Pace pace;
    pace.bytes_per_second = static_cast<double>(media.size()) / duration_seconds;
    std::atomic<std::uint64_t> requests{0};
    std::atomic<std::uint64_t> duplicates{0};
    std::mutex seen_mutex;
    std::map<std::uint64_t, unsigned> seen;
    miniav::test::LoopbackHttpServer server([&](const std::string& request, std::size_t) {
        miniav::test::LoopbackHttpReply reply;
        const auto marker = request.find("Range: bytes=");
        if (marker == std::string::npos)
            return reply;
        const auto first_begin = marker + std::string("Range: bytes=").size();
        const auto dash = request.find('-', first_begin);
        const auto end = request.find("\r\n", dash);
        if (dash == std::string::npos || end == std::string::npos)
            return reply;
        const auto first = std::stoull(request.substr(first_begin, dash - first_begin));
        const auto wanted_last = std::stoull(request.substr(dash + 1, end - dash - 1));
        if (first >= media.size() || wanted_last < first)
            return reply;
        ++requests;
        {
            std::lock_guard<std::mutex> lock(seen_mutex);
            if (++seen[first] > 1)
                ++duplicates;
        }
        const auto last = std::min<std::uint64_t>(wanted_last, media.size() - 1);
        const auto count = static_cast<std::size_t>(last - first + 1);
        reply.chunks.push_back({"HTTP/1.1 206 Partial Content\r\n"
            "Content-Range: bytes " + std::to_string(first) + "-" +
            std::to_string(last) + "/" + std::to_string(media.size()) +
            "\r\nContent-Length: " + std::to_string(count) +
            "\r\nConnection: close\r\n\r\n"});
        constexpr std::size_t block = 16U * 1024U;
        for (std::size_t i = 0; i < count; i += block) {
            const auto amount = std::min(block, count - i);
            miniav::test::LoopbackHttpChunk chunk;
            chunk.bytes = media.substr(static_cast<std::size_t>(first) + i, amount);
            chunk.before_send = [&pace, amount] { pace.send_after(amount); };
            reply.chunks.push_back(std::move(chunk));
        }
        return reply;
    }, 256, true);
    if (!server.valid()) {
        std::cerr << server.error() << '\n';
        return false;
    }
    std::cout << "[A1 CONFIG] media_bytes=" << media.size()
              << " duration_s=" << duration_seconds
              << " bitrate_bps=" << media.size() * 8.0 / duration_seconds
              << " limit_bytes_per_second=" << pace.bytes_per_second
              << " chunk_bytes=524288 ring_bytes=8388608 workers=2\n";
    AsyncPlayerController controller(miniav::test::make_test_pipeline_factory());
    const auto url = "http://127.0.0.1:" + std::to_string(server.port()) + "/long.mp4";
    if (!controller.submit({PlayerCommandType::Open, url}))
        return false;
    auto started = clock_type::time_point{};
    auto last_advance = clock_type::time_point{};
    auto previous = 0.0;
    unsigned stalls = 0;
    bool in_stall = false;
    bool passed = false;
    bool interrupted_state = false;
    const auto overall_start = clock_type::now();
    while (clock_type::now() - overall_start < 650s) {
        std::this_thread::sleep_for(1s);
        const auto now = clock_type::now();
        const auto status = controller.status();
        if (status.player.state == PlayerState::Error) {
            std::cout << "[A1 ERROR] " << status.player.error_message << '\n';
            break;
        }
        if (started != clock_type::time_point{} &&
            status.player.state != PlayerState::Playing &&
            status.player.state != PlayerState::Completed)
            interrupted_state = true;
        if (status.player.state == PlayerState::Playing && started == clock_type::time_point{}) {
            started = now;
            last_advance = now;
        }
        if (status.player.position_seconds > previous + 0.01) {
            previous = status.player.position_seconds;
            last_advance = now;
            in_stall = false;
        } else if (started != clock_type::time_point{} &&
                   status.player.state == PlayerState::Playing && now - last_advance >= 2s &&
                   !in_stall) {
            ++stalls;
            in_stall = true;
        }
        const auto elapsed = started == clock_type::time_point{} ? 0.0 :
            std::chrono::duration<double>(now - started).count();
        if (static_cast<int>(elapsed) % 30 == 0 ||
            status.player.state == PlayerState::Completed) {
            const auto network = pace.snapshot();
            std::cout << "[A1 SAMPLE] elapsed_s=" << elapsed
                      << " position_s=" << status.player.position_seconds
                      << " state=" << player_state_name(status.player.state)
                      << " requests=" << requests.load()
                      << " scheduled_bytes=" << network.scheduled
                      << " stalls=" << stalls << std::endl;
        }
        if (elapsed >= 600.0 && status.player.position_seconds >= 598.0 &&
            (status.player.state == PlayerState::Playing ||
             status.player.state == PlayerState::Completed)) {
            passed = !interrupted_state;
            break;
        }
        if (status.player.state == PlayerState::Completed)
            break;
    }
    PlayerCommand stop;
    stop.type = PlayerCommandType::Stop;
    controller.submit(stop);
    controller.request_close();
    pace.stop();
    const auto network = pace.snapshot();
    const auto elapsed = started == clock_type::time_point{} ? 0.0 :
        std::chrono::duration<double>(clock_type::now() - started).count();
    const auto download_seconds = network.start == clock_type::time_point{} ? 0.0 :
        std::chrono::duration<double>(clock_type::now() - network.start).count();
    std::cout << "[A1 RESULT] pass=" << passed << " playback_s=" << elapsed
              << " scheduled_bytes=" << network.scheduled
              << " throughput_bps=" << (download_seconds > 0 ? network.scheduled * 8.0 / download_seconds : 0.0)
              << " requests=" << requests.load() << " duplicates=" << duplicates.load()
              << " position_gap_over_2s=" << stalls
              << " interrupted_state=" << interrupted_state << std::endl;
    return passed;
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2)
        return 2;
    return run(argv[1]) ? 0 : 1;
}
