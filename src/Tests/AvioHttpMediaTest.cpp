#include "Media/MediaReader.h"
#include "Media/DataSource/DataSourceAvioBridge.h"
#include "Player/AsyncPlayerController.h"
#include "Tests/Support/LoopbackHttpServer.h"
#include "Tests/Support/TestPipeline.h"
#include "Tests/Support/TestRunner.h"
#include "Tests/Support/TestWait.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <map>
#include <libavutil/error.h>
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>

namespace {
using namespace std::chrono_literals;
std::string media_bytes;
std::string tail_media_bytes;

class BlockingSource final : public IDataSource {
public:
    DataSourceOperationResult open(const std::string&) override {
        return {DataSourceOperationStatus::Success, {}};
    }
    DataSourceReadResult read(std::uint8_t*, std::size_t) override {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            waiting_.store(true);
            changed_.wait(lock, [&] { return cancelled_; });
        }
        return {DataSourceReadStatus::Cancelled, 0, {}};
    }
    DataSourceOperationResult seek(std::int64_t, SeekOrigin) override {
        return {DataSourceOperationStatus::Success, {}};
    }
    DataSourceSizeResult size() override {
        return {DataSourceSizeStatus::Known, 1024, {}};
    }
    void cancel() noexcept override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            cancelled_ = true;
        }
        changed_.notify_all();
    }
    bool waiting() const noexcept { return waiting_.load(); }
private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::atomic<bool> waiting_{false};
    bool cancelled_ = false;
};

bool bridge_stop_and_timeout() {
    for (bool timeout : {false, true}) {
        auto source = std::make_shared<BlockingSource>();
        auto interrupt = std::make_shared<PlaybackIoInterrupt>(
            timeout ? 40ms : 5s);
        DataSourceAvioBridge bridge(source, interrupt);
        if (!bridge.open("memory"))
            return false;
        std::atomic<bool> done{false};
        int returned = 0;
        interrupt->begin_operation();
        std::thread reading([&] {
            std::uint8_t byte = 0;
            returned = avio_read(bridge.context(), &byte, 1);
            done.store(true);
        });
        bool okay = miniav::test::wait_until([&] { return source->waiting(); }, 2s, 1ms);
        if (timeout)
            okay = okay && miniav::test::wait_until([&] {
                return interrupt->timed_out();
            }, 2s, 1ms);
        const auto start = std::chrono::steady_clock::now();
        if (!timeout)
            interrupt->request_stop();
        const bool woke = miniav::test::wait_until([&] { return done.load(); }, 2s, 1ms);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        interrupt->end_operation();
        source->cancel();
        reading.join();
        std::cout << "[ AVIO " << (timeout ? "TIMEOUT" : "STOP")
                  << " ] callback_return=" << returned
                  << " signal_to_return_ms=" << elapsed << '\n';
        if (!okay || !woke || returned != AVERROR_EXIT || elapsed >= 100)
            return false;
    }
    return true;
}

miniav::test::LoopbackHttpReply reply_for(
    const std::string& request, std::atomic<std::size_t>& ranges,
    const std::string& content = media_bytes) {
    miniav::test::LoopbackHttpReply reply;
    if (request.find("GET /missing ") != std::string::npos) {
        reply.chunks.push_back({"HTTP/1.1 404 Not Found\r\n"
                                "Content-Length: 0\r\nConnection: close\r\n\r\n"});
        return reply;
    }
    const auto marker = request.find("Range: bytes=");
    if (marker == std::string::npos) {
        reply.chunks.push_back({"HTTP/1.1 400 Bad Request\r\n"
                                "Content-Length: 0\r\nConnection: close\r\n\r\n"});
        return reply;
    }
    ++ranges;
    const auto first_begin = marker + std::string("Range: bytes=").size();
    const auto dash = request.find('-', first_begin);
    const auto end = request.find("\r\n", dash);
    if (dash == std::string::npos || end == std::string::npos)
        return reply;
    const auto first = std::stoull(request.substr(first_begin, dash - first_begin));
    const auto wanted_last = std::stoull(request.substr(dash + 1, end - dash - 1));
    if (first >= content.size() || wanted_last < first) {
        reply.chunks.push_back({"HTTP/1.1 416 Range Not Satisfiable\r\n"
                                "Content-Length: 0\r\nConnection: close\r\n\r\n"});
        return reply;
    }
    const auto last = std::min<std::uint64_t>(wanted_last, content.size() - 1);
    const auto body = content.substr(static_cast<std::size_t>(first),
                                         static_cast<std::size_t>(last - first + 1));
    reply.chunks.push_back({"HTTP/1.1 206 Partial Content\r\n"
        "Content-Range: bytes " + std::to_string(first) + "-" +
        std::to_string(last) + "/" + std::to_string(content.size()) +
        "\r\nContent-Length: " + std::to_string(body.size()) +
        "\r\nConnection: close\r\n\r\n" + body});
    return reply;
}

bool reader_http_open_seek_and_404() {
    std::atomic<std::size_t> ranges{0};
    std::atomic<std::size_t> missing{0};
    miniav::test::LoopbackHttpServer server(
        [&](const std::string& request, std::size_t) {
            if (request.find("GET /missing ") != std::string::npos)
                ++missing;
            return reply_for(request, ranges);
        }, 64, true);
    if (!server.valid())
        return false;
    const auto base = "http://127.0.0.1:" + std::to_string(server.port());
    MediaReader reader;
    if (!reader.open(base + "/video") || reader.get_video_stream_index() < 0)
        return false;
    int packets = 0;
    for (int i = 0; i < 12; ++i) {
        AVPacketPtr packet;
        if (reader.read_one_packet(packet) != PacketReadResult::Packet || !packet)
            return false;
        ++packets;
    }
    if (!reader.seek_seconds(7.0))
        return false;
    AVPacketPtr after_seek;
    if (reader.read_one_packet(after_seek) != PacketReadResult::Packet ||
        !after_seek || after_seek->pts == AV_NOPTS_VALUE)
        return false;
    bool eof = false;
    for (int i = 0; i < 1000; ++i) {
        AVPacketPtr packet;
        const auto result = reader.read_one_packet(packet);
        if (result == PacketReadResult::Eof) {
            eof = true;
            break;
        }
        if (result != PacketReadResult::Packet)
            return false;
    }
    if (!eof || !reader.seek_seconds(7.0) ||
        reader.read_one_packet(after_seek) != PacketReadResult::Packet)
        return false;
    reader.request_stop();
    AVPacketPtr stopped;
    if (reader.read_one_packet(stopped) != PacketReadResult::Stopped)
        return false;
    MediaReader missing_reader;
    if (missing_reader.open(base + "/missing") || missing.load() != 1 ||
        missing_reader.last_error_message().find("404") == std::string::npos)
        return false;
    std::cout << "[ AVIO HTTP ] packets=" << packets << " range_requests="
              << ranges.load() << " missing=" << missing.load() << '\n';
    return ranges.load() >= 1;
}

bool controller_http_playback_seek_stop() {
    std::atomic<std::size_t> ranges{0};
    miniav::test::LoopbackHttpServer server(
        [&](const std::string& request, std::size_t) {
            return reply_for(request, ranges);
        }, 64, true);
    if (!server.valid())
        return false;
    AsyncPlayerController controller(miniav::test::make_test_pipeline_factory());
    const auto url = "http://127.0.0.1:" + std::to_string(server.port()) + "/video";
    if (!controller.submit({PlayerCommandType::Open, url}) ||
        !miniav::test::wait_until([&] {
            return controller.status().player.state == PlayerState::Playing;
        }, 5s, 5ms))
        return false;
    if (!controller.submit({PlayerCommandType::Pause, ""}) ||
        !miniav::test::wait_until([&] {
            return controller.status().player.state == PlayerState::Paused;
        }, 3s, 5ms))
        return false;
    const auto paused_position = controller.status().player.position_seconds;
    std::this_thread::sleep_for(80ms);
    if (std::abs(controller.status().player.position_seconds - paused_position) > 0.15 ||
        !controller.submit({PlayerCommandType::Resume, ""}) ||
        !miniav::test::wait_until([&] {
            return controller.status().player.state == PlayerState::Playing;
        }, 3s, 5ms))
        return false;
    if (!controller.submit({PlayerCommandType::Seek, "", 7.0}) ||
        !miniav::test::wait_until([&] {
            const auto status = controller.status();
            return status.command.type == PlayerCommandType::Seek &&
                   status.command.phase == CommandPhase::Succeeded &&
                   status.player.state == PlayerState::Playing;
        }, 5s, 5ms))
        return false;
    if (!controller.submit({PlayerCommandType::Stop, ""}) ||
        !miniav::test::wait_until([&] {
            const auto status = controller.status();
            return status.command.type == PlayerCommandType::Stop &&
                   status.command.phase == CommandPhase::Succeeded &&
                   status.player.state == PlayerState::Stopped;
        }, 5s, 5ms))
        return false;
    std::cout << "[ HTTP PLAYER ] range_requests=" << ranges.load() << '\n';
    return ranges.load() >= 2;
}

bool controller_http_natural_eof() {
    std::atomic<std::size_t> ranges{0};
    miniav::test::LoopbackHttpServer server(
        [&](const std::string& request, std::size_t) {
            return reply_for(request, ranges);
        }, 64, true);
    if (!server.valid())
        return false;
    AsyncPlayerController controller(miniav::test::make_test_pipeline_factory());
    const auto url = "http://127.0.0.1:" + std::to_string(server.port()) + "/video";
    if (!controller.submit({PlayerCommandType::Open, url}) ||
        !miniav::test::wait_until([&] {
            const auto state = controller.status().player.state;
            return state == PlayerState::Completed || state == PlayerState::Error;
        }, 14s, 10ms))
        return false;
    const auto status = controller.status();
    std::cout << "[ HTTP EOF ] state=" << player_state_name(status.player.state)
              << " position_s=" << status.player.position_seconds
              << " range_requests=" << ranges.load() << '\n';
    return status.player.state == PlayerState::Completed &&
           status.player.error_message.empty() &&
           status.player.position_seconds >= 9.0 && ranges.load() >= 2;
}

bool nested_external_resource_is_rejected() {
    std::atomic<std::size_t> ranges{0};
    std::atomic<std::size_t> external_requests{0};
    std::string playlist;
    miniav::test::LoopbackHttpServer server(
        [&](const std::string& request, std::size_t) {
            if (request.find("GET /segment.mp4 ") != std::string::npos) {
                ++external_requests;
                miniav::test::LoopbackHttpReply reply;
                reply.chunks.push_back({"HTTP/1.1 404 Not Found\r\n"
                                        "Content-Length: 0\r\nConnection: close\r\n\r\n"});
                return reply;
            }
            return reply_for(request, ranges, playlist);
        }, 16, true);
    if (!server.valid())
        return false;
    const auto base = "http://127.0.0.1:" + std::to_string(server.port());
    playlist = "<?xml version=\"1.0\"?>\n"
        "<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\" type=\"static\" "
        "mediaPresentationDuration=\"PT10S\" minBufferTime=\"PT1S\" "
        "profiles=\"urn:mpeg:dash:profile:isoff-on-demand:2011\">"
        "<Period duration=\"PT10S\"><AdaptationSet mimeType=\"video/mp4\" "
        "contentType=\"video\"><Representation id=\"0\" codecs=\"avc1.640028\" "
        "bandwidth=\"700000\"><BaseURL>" + base + "/segment.mp4</BaseURL>"
        "<SegmentBase indexRange=\"512-1023\"><Initialization range=\"0-511\"/>"
        "</SegmentBase></Representation></AdaptationSet></Period></MPD>";
    MediaReader reader;
    const bool opened = reader.open(base + "/playlist.mpd");
    std::cout << "[ EXTERNAL IO ] opened=" << opened
              << " source_ranges=" << ranges.load()
              << " external_requests=" << external_requests.load()
              << " error=" << reader.last_error_message() << '\n';
    return !opened && ranges.load() == 1 && external_requests.load() == 0 &&
           reader.last_av_result() == AVERROR(ENOSYS) &&
           reader.last_error_message().find("external resources") != std::string::npos;
}

bool controller_404_and_retry_terminal() {
    std::atomic<std::size_t> ranges{0};
    std::atomic<std::size_t> failed_ranges{0};
    std::atomic<bool> playing{false};
    miniav::test::LoopbackHttpServer server(
        [&](const std::string& request, std::size_t) {
            const auto marker = request.find("Range: bytes=");
            if (request.find("GET /fail ") != std::string::npos &&
                marker != std::string::npos) {
                const auto first_begin = marker + std::string("Range: bytes=").size();
                const auto first = std::stoull(request.substr(first_begin));
                if (first >= 524288) {
                    ++failed_ranges;
                    miniav::test::LoopbackHttpReply reply;
                    reply.chunks.push_back({"HTTP/1.1 500 Internal Server Error\r\n"
                                            "Content-Length: 0\r\nConnection: close\r\n\r\n"});
                    return reply;
                }
            }
            return reply_for(request, ranges);
        }, 64, true);
    if (!server.valid())
        return false;
    const auto base = "http://127.0.0.1:" + std::to_string(server.port());
    {
        AsyncPlayerController controller(miniav::test::make_test_pipeline_factory());
        if (!controller.submit({PlayerCommandType::Open, base + "/missing"}) ||
            !miniav::test::wait_until([&] {
                const auto status = controller.status();
                return status.player.state == PlayerState::Error &&
                       status.player.error_message.find("404") != std::string::npos;
            }, 3s, 5ms))
            return false;
    }
    {
        AsyncPlayerController controller(miniav::test::make_test_pipeline_factory());
        if (!controller.submit({PlayerCommandType::Open, base + "/fail"}) ||
            !miniav::test::wait_until([&] {
                const auto state = controller.status().player.state;
                return state == PlayerState::Playing || state == PlayerState::Error;
            }, 5s, 5ms))
            return false;
        playing.store(controller.status().player.state == PlayerState::Playing);
        if (!miniav::test::wait_until([&] {
                return controller.status().player.state == PlayerState::Error;
            }, 5s, 5ms))
            return false;
        const auto status = controller.status();
        std::cout << "[ HTTP FAILURE ] played=" << playing.load()
                  << " failed_range_attempts=" << failed_ranges.load()
                  << " error=" << status.player.error_message << '\n';
        if (!playing.load() || failed_ranges.load() < 3 ||
            failed_ranges.load() > 6 ||
            status.player.error_message.find("500") == std::string::npos)
            return false;
    }
    return true;
}

bool controller_disconnect_reaches_bounded_error() {
    std::atomic<std::size_t> ranges{0};
    std::atomic<std::size_t> disconnects{0};
    miniav::test::LoopbackHttpServer server(
        [&](const std::string& request, std::size_t) {
            auto reply = reply_for(request, ranges);
            const auto marker = request.find("Range: bytes=");
            if (marker != std::string::npos && !reply.chunks.empty()) {
                const auto first = std::stoull(request.substr(
                    marker + std::string("Range: bytes=").size()));
                if (first >= 524288) {
                    ++disconnects;
                    const auto split = reply.chunks.front().bytes.find("\r\n\r\n");
                    if (split != std::string::npos)
                        reply.chunks.front().bytes.resize(split + 4 + 256);
                    reply.reset_after_send = true;
                }
            }
            return reply;
        }, 64, true);
    if (!server.valid())
        return false;
    AsyncPlayerController controller(miniav::test::make_test_pipeline_factory());
    const auto url = "http://127.0.0.1:" + std::to_string(server.port()) + "/video";
    if (!controller.submit({PlayerCommandType::Open, url}) ||
        !miniav::test::wait_until([&] {
            const auto state = controller.status().player.state;
            return state == PlayerState::Playing || state == PlayerState::Error;
        }, 5s, 5ms))
        return false;
    const bool played = controller.status().player.state == PlayerState::Playing;
    const auto first_disconnect = std::chrono::steady_clock::now();
    if (!miniav::test::wait_until([&] { return disconnects.load() > 0; }, 5s, 5ms) ||
        !miniav::test::wait_until([&] {
            return controller.status().player.state == PlayerState::Error;
        }, 5s, 5ms))
        return false;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - first_disconnect).count();
    const auto message = controller.status().player.error_message;
    std::cout << "[ HTTP DISCONNECT ] played=" << played
              << " attempts=" << disconnects.load()
              << " terminal_ms=" << elapsed << " error=" << message << '\n';
    return played && disconnects.load() >= 3 && disconnects.load() <= 6 &&
           elapsed < 5000 && message.find("range=") != std::string::npos;
}

bool controller_stop_interrupts_open() {
    std::atomic<bool> entered{false};
    std::mutex mutex;
    std::condition_variable changed;
    bool release = false;
    std::atomic<std::size_t> ranges{0};
    miniav::test::LoopbackHttpServer server(
        [&](const std::string& request, std::size_t) {
            auto reply = reply_for(request, ranges);
            if (!reply.chunks.empty())
                reply.chunks.front().before_send = [&] {
                    entered.store(true);
                    std::unique_lock<std::mutex> lock(mutex);
                    changed.wait(lock, [&] { return release; });
                };
            return reply;
        }, 8, true);
    if (!server.valid())
        return false;
    const auto url = "http://127.0.0.1:" + std::to_string(server.port()) + "/video";
    AsyncPlayerController controller(miniav::test::make_test_pipeline_factory());
    bool okay = controller.submit({PlayerCommandType::Open, url});
    okay = okay && miniav::test::wait_until([&] { return entered.load(); }, 3s, 5ms);
    const auto start = std::chrono::steady_clock::now();
    okay = okay && controller.submit({PlayerCommandType::Stop, ""});
    okay = okay && miniav::test::wait_until([&] {
        const auto status = controller.status();
        return status.command.type == PlayerCommandType::Stop &&
               status.command.phase == CommandPhase::Succeeded;
    }, 3s, 5ms);
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    {
        std::lock_guard<std::mutex> lock(mutex);
        release = true;
    }
    changed.notify_all();
    controller.request_close();
    std::cout << "[ AVIO STOP OPEN ] completed_ms=" << milliseconds << '\n';
    return okay && milliseconds < 100;
}

bool ffmpeg_open_stop_during_tail_seek() {
    std::atomic<bool> entered{false};
    std::atomic<std::size_t> ranges{0};
    std::mutex mutex;
    std::condition_variable changed;
    bool release = false;
    miniav::test::LoopbackHttpServer server(
        [&](const std::string& request, std::size_t) {
            auto reply = reply_for(request, ranges, tail_media_bytes);
            const auto marker = request.find("Range: bytes=");
            if (marker != std::string::npos && !reply.chunks.empty()) {
                const auto first = std::stoull(request.substr(
                    marker + std::string("Range: bytes=").size()));
                if (first != 0)
                    reply.chunks.front().before_send = [&] {
                        entered.store(true);
                        std::unique_lock<std::mutex> lock(mutex);
                        changed.wait(lock, [&] { return release; });
                    };
            }
            return reply;
        }, 64, true);
    if (!server.valid())
        return false;
    MediaReader reader;
    std::atomic<bool> done{false};
    bool opened = false;
    const auto url = "http://127.0.0.1:" + std::to_string(server.port()) + "/tail";
    std::thread opening([&] { opened = reader.open(url); done.store(true); });
    bool okay = miniav::test::wait_until([&] { return entered.load(); }, 3s, 1ms);
    std::this_thread::sleep_for(20ms);
    const auto start = std::chrono::steady_clock::now();
    reader.request_stop();
    okay = okay && miniav::test::wait_until([&] { return done.load(); }, 2s, 1ms);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    {
        std::lock_guard<std::mutex> lock(mutex);
        release = true;
    }
    changed.notify_all();
    opening.join();
    std::cout << "[ AVIO FFMPEG OPEN STOP ] completed_ms=" << elapsed
              << " av_result=" << reader.last_av_result()
              << " raw_ffmpeg=" << reader.last_raw_av_result()
              << " ranges=" << ranges.load() << '\n';
    return okay && !opened && elapsed < 100 &&
           reader.last_av_result() == AVERROR_EXIT;
}

bool ffmpeg_open_timeout_during_tail_seek() {
    std::atomic<bool> entered{false};
    std::atomic<std::size_t> ranges{0};
    std::mutex mutex;
    std::condition_variable changed;
    bool release = false;
    miniav::test::LoopbackHttpServer server(
        [&](const std::string& request, std::size_t) {
            auto reply = reply_for(request, ranges, tail_media_bytes);
            const auto marker = request.find("Range: bytes=");
            if (marker != std::string::npos && !reply.chunks.empty()) {
                const auto first = std::stoull(request.substr(
                    marker + std::string("Range: bytes=").size()));
                if (first != 0)
                    reply.chunks.front().before_send = [&] {
                        entered.store(true);
                        std::unique_lock<std::mutex> lock(mutex);
                        changed.wait(lock, [&] { return release; });
                    };
            }
            return reply;
        }, 64, true);
    if (!server.valid())
        return false;
    auto interrupt = std::make_shared<PlaybackIoInterrupt>(250ms);
    MediaReader reader;
    reader.set_io_interrupt(interrupt);
    std::atomic<bool> done{false};
    bool opened = false;
    const auto url = "http://127.0.0.1:" + std::to_string(server.port()) + "/tail";
    std::thread opening([&] { opened = reader.open(url); done.store(true); });
    bool okay = miniav::test::wait_until([&] { return entered.load(); }, 3s, 1ms);
    okay = okay && miniav::test::wait_until([&] { return interrupt->timed_out(); }, 2s, 1ms);
    const auto start = std::chrono::steady_clock::now();
    okay = okay && miniav::test::wait_until([&] { return done.load(); }, 2s, 1ms);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    {
        std::lock_guard<std::mutex> lock(mutex);
        release = true;
    }
    changed.notify_all();
    opening.join();
    std::cout << "[ AVIO FFMPEG OPEN TIMEOUT ] return_ms=" << elapsed
              << " av_result=" << reader.last_av_result()
              << " raw_ffmpeg=" << reader.last_raw_av_result() << '\n';
    return okay && !opened && elapsed < 100 && reader.timed_out() &&
           reader.last_av_result() == AVERROR_EXIT;
}

bool ffmpeg_read_stop_during_range_wait() {
    std::atomic<bool> entered{false};
    std::atomic<std::size_t> ranges{0};
    std::mutex mutex;
    std::condition_variable changed;
    bool release = false;
    miniav::test::LoopbackHttpServer server(
        [&](const std::string& request, std::size_t) {
            auto reply = reply_for(request, ranges);
            const auto marker = request.find("Range: bytes=");
            if (marker != std::string::npos && !reply.chunks.empty()) {
                const auto first = std::stoull(request.substr(
                    marker + std::string("Range: bytes=").size()));
                if (first != 0)
                    reply.chunks.front().before_send = [&] {
                        entered.store(true);
                        std::unique_lock<std::mutex> lock(mutex);
                        changed.wait(lock, [&] { return release; });
                    };
            }
            return reply;
        }, 64, true);
    if (!server.valid())
        return false;
    MediaReader reader;
    const auto url = "http://127.0.0.1:" + std::to_string(server.port()) + "/video";
    if (!reader.open(url)) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            release = true;
        }
        changed.notify_all();
        return false;
    }
    std::atomic<bool> done{false};
    std::atomic<bool> in_read{false};
    PacketReadResult result = PacketReadResult::Packet;
    std::atomic<std::size_t> packets{0};
    std::thread reading([&] {
        for (;;) {
            AVPacketPtr packet;
            in_read.store(true);
            result = reader.read_one_packet(packet);
            in_read.store(false);
            if (result != PacketReadResult::Packet)
                break;
            ++packets;
        }
        done.store(true);
    });
    bool okay = miniav::test::wait_until([&] { return entered.load(); }, 3s, 1ms);
    std::this_thread::sleep_for(80ms);
    const auto before = packets.load();
    std::this_thread::sleep_for(25ms);
    okay = okay && !done.load() && in_read.load() && packets.load() == before;
    const auto start = std::chrono::steady_clock::now();
    reader.request_stop();
    okay = okay && miniav::test::wait_until([&] { return done.load(); }, 2s, 1ms);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    {
        std::lock_guard<std::mutex> lock(mutex);
        release = true;
    }
    changed.notify_all();
    reading.join();
    std::cout << "[ AVIO FFMPEG READ STOP ] completed_ms=" << elapsed
              << " av_result=" << reader.last_av_result()
              << " raw_ffmpeg=" << reader.last_raw_av_result()
              << " packets=" << packets.load() << '\n';
    return okay && result == PacketReadResult::Stopped && elapsed < 100 &&
           reader.last_av_result() == AVERROR_EXIT;
}

bool ffmpeg_read_timeout_during_range_wait() {
    std::atomic<bool> entered{false};
    std::atomic<std::size_t> ranges{0};
    std::mutex mutex;
    std::condition_variable changed;
    bool release = false;
    miniav::test::LoopbackHttpServer server(
        [&](const std::string& request, std::size_t) {
            auto reply = reply_for(request, ranges);
            const auto marker = request.find("Range: bytes=");
            if (marker != std::string::npos && !reply.chunks.empty()) {
                const auto first = std::stoull(request.substr(
                    marker + std::string("Range: bytes=").size()));
                if (first != 0)
                    reply.chunks.front().before_send = [&] {
                        entered.store(true);
                        std::unique_lock<std::mutex> lock(mutex);
                        changed.wait(lock, [&] { return release; });
                    };
            }
            return reply;
        }, 64, true);
    if (!server.valid())
        return false;
    auto interrupt = std::make_shared<PlaybackIoInterrupt>(500ms);
    MediaReader reader;
    reader.set_io_interrupt(interrupt);
    const auto url = "http://127.0.0.1:" + std::to_string(server.port()) + "/video";
    if (!reader.open(url)) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            release = true;
        }
        changed.notify_all();
        return false;
    }
    std::atomic<bool> done{false};
    PacketReadResult result = PacketReadResult::Packet;
    std::thread reading([&] {
        for (;;) {
            AVPacketPtr packet;
            result = reader.read_one_packet(packet);
            if (result != PacketReadResult::Packet)
                break;
        }
        done.store(true);
    });
    bool okay = miniav::test::wait_until([&] { return entered.load(); }, 3s, 1ms);
    okay = okay && miniav::test::wait_until([&] { return interrupt->timed_out(); }, 2s, 1ms);
    const auto start = std::chrono::steady_clock::now();
    okay = okay && miniav::test::wait_until([&] { return done.load(); }, 2s, 1ms);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    {
        std::lock_guard<std::mutex> lock(mutex);
        release = true;
    }
    changed.notify_all();
    reading.join();
    std::cout << "[ AVIO FFMPEG READ TIMEOUT ] return_ms=" << elapsed
              << " av_result=" << reader.last_av_result()
              << " raw_ffmpeg=" << reader.last_raw_av_result() << '\n';
    return okay && result == PacketReadResult::Error && elapsed < 100 &&
           reader.timed_out() && reader.last_av_result() == AVERROR_EXIT;
}

bool controller_close_reclaims_blocked_network_session() {
    const auto thread_count = [] {
        DWORD count = 0;
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE)
            return count;
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        if (Thread32First(snapshot, &entry)) {
            do {
                if (entry.th32OwnerProcessID == GetCurrentProcessId())
                    ++count;
            } while (Thread32Next(snapshot, &entry));
        }
        CloseHandle(snapshot);
        return count;
    };
    DWORD handles_before = 0;
    if (!GetProcessHandleCount(GetCurrentProcess(), &handles_before))
        return false;
    PROCESS_MEMORY_COUNTERS_EX memory_before{};
    memory_before.cb = sizeof(memory_before);
    if (!GetProcessMemoryInfo(GetCurrentProcess(),
                              reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory_before),
                              sizeof(memory_before)))
        return false;
    const auto threads_before = thread_count();
    std::int64_t close_ms = 0;
    bool okay = false;
    {
        std::atomic<bool> entered{false};
        std::atomic<std::size_t> ranges{0};
        std::mutex mutex;
        std::condition_variable changed;
        bool release = false;
        miniav::test::LoopbackHttpServer server(
            [&](const std::string& request, std::size_t) {
                auto reply = reply_for(request, ranges);
                const auto marker = request.find("Range: bytes=");
                if (marker != std::string::npos && !reply.chunks.empty()) {
                    const auto first = std::stoull(request.substr(
                        marker + std::string("Range: bytes=").size()));
                    if (first != 0)
                        reply.chunks.front().before_send = [&] {
                            entered.store(true);
                            std::unique_lock<std::mutex> lock(mutex);
                            changed.wait(lock, [&] { return release; });
                        };
                }
                return reply;
            }, 64, true);
        if (!server.valid())
            return false;
        {
            AsyncPlayerController controller(miniav::test::make_test_pipeline_factory());
            const auto url = "http://127.0.0.1:" +
                             std::to_string(server.port()) + "/video";
            okay = controller.submit({PlayerCommandType::Open, url}) &&
                   miniav::test::wait_until([&] {
                       return controller.status().player.state == PlayerState::Playing;
                   }, 5s, 5ms) &&
                   miniav::test::wait_until([&] { return entered.load(); }, 3s, 5ms);
            const auto start = std::chrono::steady_clock::now();
            controller.request_close();
            okay = okay && miniav::test::wait_until([&] {
                return controller.status().closed;
            }, 1s, 5ms);
            close_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count();
            {
                std::lock_guard<std::mutex> lock(mutex);
                release = true;
            }
            changed.notify_all();
        }
    }
    DWORD handles_after = 0;
    const bool handles_reclaimed = miniav::test::wait_until([&] {
        return GetProcessHandleCount(GetCurrentProcess(), &handles_after) &&
               handles_after <= handles_before + 12;
    }, 2s, 20ms);
    PROCESS_MEMORY_COUNTERS_EX memory_after{};
    memory_after.cb = sizeof(memory_after);
    if (!GetProcessMemoryInfo(GetCurrentProcess(),
                              reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory_after),
                              sizeof(memory_after)))
        return false;
    const auto threads_after = thread_count();
    std::cout << "[ HTTP CLOSE ] close_ms=" << close_ms
              << " handles_before=" << handles_before
              << " handles_after=" << handles_after
              << " threads_before=" << threads_before
              << " threads_after=" << threads_after
              << " private_before=" << memory_before.PrivateUsage
              << " private_after=" << memory_after.PrivateUsage << '\n';
    return okay && close_ms < 1000 && handles_reclaimed;
}

bool gui_opens_http_and_exits_after_stop() {
    std::atomic<std::size_t> ranges{0};
    miniav::test::LoopbackHttpServer server(
        [&](const std::string& request, std::size_t) {
            return reply_for(request, ranges);
        }, 64, true);
    if (!server.valid())
        return false;
    char module_path[MAX_PATH]{};
    if (!GetModuleFileNameA(nullptr, module_path, MAX_PATH))
        return false;
    std::string executable(module_path);
    const auto slash = executable.find_last_of("\\/");
    if (slash == std::string::npos)
        return false;
    executable.resize(slash + 1);
    const auto log_path = executable + "stage08-gui-child.log";
    executable += "MiniAV.exe";
    const auto url = "http://127.0.0.1:" + std::to_string(server.port()) + "/video";
    std::string command = "\"" + executable + "\" --diagnostic-media \"" + url +
        "\" --diagnostic-cycles 1 --diagnostic-play-ms 400 --diagnostic-settle-ms 0";
    std::vector<char> mutable_command(command.begin(), command.end());
    mutable_command.push_back('\0');
    SetEnvironmentVariableA("SDL_AUDIODRIVER", "dummy");
    SECURITY_ATTRIBUTES security{};
    security.nLength = sizeof(security);
    security.bInheritHandle = TRUE;
    HANDLE log = CreateFileA(log_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                             &security, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (log == INVALID_HANDLE_VALUE)
        return false;
    STARTUPINFOA start_info{};
    start_info.cb = sizeof(start_info);
    start_info.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    start_info.wShowWindow = SW_HIDE;
    start_info.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    start_info.hStdOutput = log;
    start_info.hStdError = log;
    PROCESS_INFORMATION process{};
    const auto started = std::chrono::steady_clock::now();
    if (!CreateProcessA(executable.c_str(), mutable_command.data(), nullptr, nullptr,
                        TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &start_info, &process)) {
        CloseHandle(log);
        return false;
    }
    const auto wait = WaitForSingleObject(process.hProcess, 15000);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    DWORD exit_code = 9999;
    if (wait == WAIT_OBJECT_0)
        GetExitCodeProcess(process.hProcess, &exit_code);
    else
        TerminateProcess(process.hProcess, 9);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(log);
    std::ifstream output(log_path);
    const std::string child_log(std::istreambuf_iterator<char>{output}, {});
    const auto stop_marker = child_log.find("stopToExitMs=");
    long stop_to_exit = -1;
    if (stop_marker != std::string::npos)
        stop_to_exit = std::stol(child_log.substr(stop_marker + 13));
    std::cout << "[ HTTP GUI ] exit=" << exit_code << " runtime_ms=" << elapsed
              << " stop_to_exit_ms=" << stop_to_exit
              << " ranges=" << ranges.load() << '\n';
    return wait == WAIT_OBJECT_0 && exit_code == 0 &&
           stop_to_exit >= 0 && stop_to_exit < 1000 && ranges.load() >= 1;
}

bool reader_long_cold_and_cached_seek() {
    std::atomic<std::size_t> ranges{0};
    std::mutex mutex;
    std::map<std::uint64_t, unsigned> requested;
    std::atomic<std::uint64_t> requested_bytes{0};
    miniav::test::LoopbackHttpServer server(
        [&](const std::string& request, std::size_t) {
            auto reply = reply_for(request, ranges);
            const auto marker = request.find("Range: bytes=");
            if (marker != std::string::npos && !reply.chunks.empty()) {
                const auto first = std::stoull(request.substr(
                    marker + std::string("Range: bytes=").size()));
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    ++requested[first];
                }
                const auto split = reply.chunks.front().bytes.find("\r\n\r\n");
                if (split != std::string::npos)
                    requested_bytes += reply.chunks.front().bytes.size() - split - 4;
            }
            return reply;
        }, 256, true);
    if (!server.valid())
        return false;
    MediaReader reader;
    const auto url = "http://127.0.0.1:" + std::to_string(server.port()) + "/long";
    if (!reader.open(url))
        return false;
    AVPacketPtr packet;
    if (reader.read_one_packet(packet) != PacketReadResult::Packet)
        return false;
    const auto start = std::chrono::steady_clock::now();
    if (!reader.seek_seconds(400.0))
        return false;
    if (reader.read_one_packet(packet) != PacketReadResult::Packet)
        return false;
    const auto cold_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    const auto base = reader.get_video_time_base();
    const auto pts = packet->pts == AV_NOPTS_VALUE ? -1.0 :
        packet->pts * static_cast<double>(base.num) / base.den;
    std::uint64_t target_first = 0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& item : requested)
            if (item.first > 20U * 1024U * 1024U) {
                target_first = item.first;
                break;
            }
    }
    if (target_first == 0)
        return false;
    for (int i = 0; i < 100; ++i)
        if (reader.read_one_packet(packet) != PacketReadResult::Packet)
            return false;
    const auto warm_start = std::chrono::steady_clock::now();
    if (!reader.seek_seconds(400.0) ||
        reader.read_one_packet(packet) != PacketReadResult::Packet)
        return false;
    const auto warm_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - warm_start).count();
    unsigned target_requests = 0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        target_requests = requested[target_first];
    }
    std::cout << "[ HTTP MEDIA SEEK ] cold_ms=" << cold_ms
              << " warm_ms=" << warm_ms << " pts=" << pts
              << " target_first=" << target_first
              << " target_requests=" << target_requests
              << " total_requests=" << ranges.load()
              << " requested_bytes=" << requested_bytes.load() << '\n';
    return pts >= 398.0 && pts <= 401.0 && target_requests == 1 &&
           cold_ms < 5000 && warm_ms < 1000;
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 3 && argc != 4)
        return 2;
    std::ifstream file(argv[1], std::ios::binary);
    if (!file)
        return 2;
    media_bytes.assign(std::istreambuf_iterator<char>(file),
                       std::istreambuf_iterator<char>());
    if (media_bytes.empty())
        return 2;
    if (argc == 4 && std::string(argv[3]) == "--long-seek") {
        const miniav::test::TestCase seek_case[] = {
            {"HTTP media cold and cached seek", reader_long_cold_and_cached_seek},
        };
        return miniav::test::run_test_cases("avio_http_long_seek", seek_case);
    }
    std::ifstream tail_file(argv[2], std::ios::binary);
    if (!tail_file)
        return 2;
    tail_media_bytes.assign(std::istreambuf_iterator<char>(tail_file),
                            std::istreambuf_iterator<char>());
    if (tail_media_bytes.empty())
        return 2;
    if (argc == 4 && std::string(argv[3]) == "--gui") {
        const miniav::test::TestCase gui_case[] = {
            {"GUI opens HTTP and exits after Stop", gui_opens_http_and_exits_after_stop},
        };
        return miniav::test::run_test_cases("avio_http_gui", gui_case);
    }
    const miniav::test::TestCase cases[] = {
        {"AVIO read Stop and playback deadline", bridge_stop_and_timeout},
        {"real WinHTTP media open, seek and 404", reader_http_open_seek_and_404},
        {"controller HTTP playback, seek and Stop", controller_http_playback_seek_stop},
        {"controller HTTP natural EOF", controller_http_natural_eof},
        {"nested external resource is rejected", nested_external_resource_is_rejected},
        {"controller HTTP 404 and bounded retry failure", controller_404_and_retry_terminal},
        {"controller disconnect reaches bounded Error", controller_disconnect_reaches_bounded_error},
        {"controller Stop interrupts network Open", controller_stop_interrupts_open},
        {"FFmpeg open Stop during tail seek", ffmpeg_open_stop_during_tail_seek},
        {"FFmpeg open timeout during tail seek", ffmpeg_open_timeout_during_tail_seek},
        {"FFmpeg read Stop during Range wait", ffmpeg_read_stop_during_range_wait},
        {"FFmpeg read timeout during Range wait", ffmpeg_read_timeout_during_range_wait},
        {"Close reclaims blocked HTTP session", controller_close_reclaims_blocked_network_session},
    };
    return miniav::test::run_test_cases("avio_http_media", cases);
}
