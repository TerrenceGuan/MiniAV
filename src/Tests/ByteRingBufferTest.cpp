#include "Media/DataSource/ByteRingBuffer.h"

#include "Tests/Support/TestRunner.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

std::vector<std::uint8_t> bytes(const std::string& value) {
    return {value.begin(), value.end()};
}

ByteRingStatus put(ByteRingBuffer& buffer, std::uint64_t generation, std::uint64_t offset,
                   const std::string& value) {
    const auto body = bytes(value);
    return buffer.commit(generation, offset, body.data(), body.size());
}

bool await_waiter(ByteRingBuffer& buffer, std::size_t ByteRingBufferStats::* field,
                  std::size_t minimum = 1) {
    const auto deadline = Clock::now() + 3s;
    while (Clock::now() < deadline) {
        if (buffer.stats().*field >= minimum)
            return true;
        std::this_thread::yield();
    }
    return false;
}

bool invalid_config_and_defaults() {
    ByteRingBuffer standard;
    const auto initial = standard.stats();
    if (initial.generation != 1 || initial.base != 0 || initial.read != 0 || initial.end != 0 ||
        initial.resident_bytes != 0 || initial.production_paused)
        return false;
    for (auto config : {ByteRingBufferConfig{0, 0, 0}, ByteRingBufferConfig{8, 8, 8},
                        ByteRingBufferConfig{8, 9, 0}}) {
        try {
            ByteRingBuffer invalid(config);
            return false;
        } catch (const std::invalid_argument&) {
        }
    }
    return ByteRingBufferConfig{}.capacity == 8U * 1024U * 1024U &&
           ByteRingBufferConfig{}.high_watermark == 6U * 1024U * 1024U &&
           ByteRingBufferConfig{}.low_watermark == 3U * 1024U * 1024U;
}

bool history_watermarks_and_capacity() {
    ByteRingBuffer buffer({16, 12, 4});
    if (put(buffer, 1, 0, "abcdefghijkl") != ByteRingStatus::Ok)
        return false;
    const auto high = buffer.stats();
    if (high.resident_bytes != 12 || high.unread_bytes != 12 || !high.production_paused)
        return false;
    auto permitted = std::async(std::launch::async, [&] { return buffer.wait_for_production(1); });
    if (!await_waiter(buffer, &ByteRingBufferStats::producer_waiters)) {
        buffer.cancel();
        return false;
    }
    std::array<std::uint8_t, 16> output{};
    const auto first = buffer.read(1, output.data(), 7);
    if (first.status != ByteRingStatus::Data || first.bytes_read != 7 ||
        std::string(output.begin(), output.begin() + 7) != "abcdefg" || buffer.stats().base != 0 ||
        buffer.stats().unread_bytes != 5 || permitted.wait_for(0ms) == std::future_status::ready) {
        buffer.cancel();
        return false;
    }
    if (buffer.read(1, output.data(), 1).status != ByteRingStatus::Data ||
        permitted.wait_for(3s) != std::future_status::ready ||
        permitted.get() != ByteRingStatus::Ok || buffer.stats().base != 0)
        return false;
    if (put(buffer, 1, 12, "mnopqrst") != ByteRingStatus::Ok)
        return false;
    const auto filled = buffer.stats();
    if (filled.base != 4 || filled.read != 8 || filled.end != 20 || filled.resident_bytes != 16 ||
        filled.unread_bytes != 12 || filled.history_bytes != 4 ||
        filled.peak_resident_bytes != 16 || filled.peak_unread_bytes != 12 ||
        !filled.production_paused)
        return false;
    const auto remaining = buffer.read(1, output.data(), output.size());
    return remaining.status == ByteRingStatus::Data && remaining.bytes_read == 12 &&
           std::string(output.begin(), output.begin() + 12) == "ijklmnopqrst" &&
           buffer.stats().peak_resident_bytes == 16;
}

bool wrap_and_rejected_commits() {
    ByteRingBuffer buffer({8, 6, 3});
    std::array<std::uint8_t, 8> output{};
    if (put(buffer, 1, 0, "abcdef") != ByteRingStatus::Ok ||
        buffer.read(1, output.data(), 5).bytes_read != 5 ||
        put(buffer, 1, 6, "ghijkl") != ByteRingStatus::Ok)
        return false;
    const auto window = buffer.stats();
    if (window.base != 4 || window.read != 5 || window.end != 12 || window.resident_bytes != 8 ||
        window.peak_resident_bytes != 8)
        return false;
    const auto result = buffer.read(1, output.data(), output.size());
    if (result.status != ByteRingStatus::Data || result.bytes_read != 7 ||
        std::string(output.begin(), output.begin() + 7) != "fghijkl")
        return false;
    const auto before = buffer.stats();
    if (put(buffer, 1, 11, "x") != ByteRingStatus::InvalidOffset ||
        put(buffer, 1, 13, "x") != ByteRingStatus::InvalidOffset ||
        put(buffer, 1, 12, "123456789") != ByteRingStatus::TooLarge ||
        buffer.commit(1, 12, nullptr, 1) != ByteRingStatus::InvalidArgument ||
        buffer.commit(1, 12, output.data(), 0) != ByteRingStatus::InvalidArgument)
        return false;
    const auto after = buffer.stats();
    if (before.base != after.base || before.read != after.read || before.end != after.end)
        return false;
    if (buffer.reset(std::numeric_limits<std::uint64_t>::max() - 1).status != ByteRingStatus::Ok ||
        put(buffer, 2, std::numeric_limits<std::uint64_t>::max() - 1, "xy") !=
            ByteRingStatus::OffsetOverflow)
        return false;
    ByteRingBuffer single({1, 1, 0});
    return put(single, 1, 0, "z") == ByteRingStatus::Ok &&
           single.read(1, output.data(), 1).bytes_read == 1 && output[0] == 'z';
}

bool full_writer_and_finish() {
    ByteRingBuffer buffer({8, 6, 3});
    if (put(buffer, 1, 0, "abcdefgh") != ByteRingStatus::Ok)
        return false;
    auto writer = std::async(std::launch::async, [&] { return put(buffer, 1, 8, "ijkl"); });
    if (!await_waiter(buffer, &ByteRingBufferStats::write_waiters)) {
        buffer.cancel();
        return false;
    }
    std::array<std::uint8_t, 12> output{};
    if (buffer.read(1, output.data(), 3).bytes_read != 3 ||
        writer.wait_for(0ms) == std::future_status::ready) {
        buffer.cancel();
        return false;
    }
    if (buffer.read(1, output.data(), 1).bytes_read != 1 ||
        writer.wait_for(3s) != std::future_status::ready || writer.get() != ByteRingStatus::Ok ||
        buffer.stats().base != 4 || buffer.stats().resident_bytes != 8 ||
        buffer.stats().peak_resident_bytes != 8)
        return false;
    if (buffer.finish(1) != ByteRingStatus::Ok || buffer.finish(1) != ByteRingStatus::Ok ||
        put(buffer, 1, 12, "m") != ByteRingStatus::Finished)
        return false;
    const auto drained = buffer.read(1, output.data(), output.size());
    return drained.status == ByteRingStatus::Data && drained.bytes_read == 8 &&
           std::string(output.begin(), output.begin() + 8) == "efghijkl" &&
           buffer.read(1, output.data(), 1).status == ByteRingStatus::Eof &&
           buffer.wait_for_production(1) == ByteRingStatus::Finished;
}

bool empty_read_finish_error_and_reset() {
    ByteRingBuffer buffer({8, 6, 3});
    std::array<std::uint8_t, 8> output{};
    auto reader = std::async(std::launch::async,
                             [&] { return buffer.read(1, output.data(), output.size()); });
    if (!await_waiter(buffer, &ByteRingBufferStats::read_waiters)) {
        buffer.cancel();
        return false;
    }
    if (put(buffer, 1, 0, "abc") != ByteRingStatus::Ok ||
        reader.wait_for(3s) != std::future_status::ready)
        return false;
    const auto first = reader.get();
    if (first.status != ByteRingStatus::Data || first.bytes_read != 3 ||
        std::string(output.begin(), output.begin() + 3) != "abc")
        return false;
    auto empty = std::async(std::launch::async, [&] { return buffer.read(1, output.data(), 1); });
    if (!await_waiter(buffer, &ByteRingBufferStats::read_waiters)) {
        buffer.cancel();
        return false;
    }
    if (buffer.finish(1) != ByteRingStatus::Ok || empty.get().status != ByteRingStatus::Eof)
        return false;
    const auto reset = buffer.reset(100);
    if (reset.status != ByteRingStatus::Ok || reset.generation != 2 || buffer.stats().base != 100 ||
        buffer.stats().read != 100 || buffer.stats().end != 100 ||
        put(buffer, 1, 3, "x") != ByteRingStatus::Stale)
        return false;
    const auto system_error = std::make_error_code(std::errc::connection_reset);
    if (put(buffer, 2, 100, "xy") != ByteRingStatus::Ok ||
        buffer.fail(2, system_error) != ByteRingStatus::Ok)
        return false;
    const auto data = buffer.read(2, output.data(), output.size());
    const auto error = buffer.read(2, output.data(), output.size());
    return data.status == ByteRingStatus::Data && data.bytes_read == 2 &&
           error.status == ByteRingStatus::Error && error.error == system_error &&
           buffer.reset(200).status == ByteRingStatus::Ok &&
           buffer.wait_for_production(3) == ByteRingStatus::Ok;
}

bool cancel_wakes_all_wait_types() {
    std::vector<double> latencies;
    for (int mode = 0; mode != 3; ++mode) {
        ByteRingBuffer buffer({8, 6, 3});
        std::array<std::uint8_t, 8> output{};
        if (mode != 0 && put(buffer, 1, 0, "abcdefgh") != ByteRingStatus::Ok)
            return false;
        auto waiter = std::async(std::launch::async, [&]() -> ByteRingStatus {
            if (mode == 0)
                return buffer.read(1, output.data(), 1).status;
            if (mode == 1)
                return put(buffer, 1, 8, "x");
            return buffer.wait_for_production(1);
        });
        auto field = mode == 0   ? &ByteRingBufferStats::read_waiters
                     : mode == 1 ? &ByteRingBufferStats::write_waiters
                                 : &ByteRingBufferStats::producer_waiters;
        if (!await_waiter(buffer, field)) {
            buffer.cancel();
            return false;
        }
        const auto start = Clock::now();
        auto first_cancel = std::async(std::launch::async, [&] { buffer.cancel(); });
        buffer.cancel();
        first_cancel.get();
        if (waiter.wait_for(3s) != std::future_status::ready ||
            waiter.get() != ByteRingStatus::Cancelled ||
            buffer.reset(100).status != ByteRingStatus::Cancelled ||
            buffer.wait_for_production(1) != ByteRingStatus::Cancelled ||
            put(buffer, 1, 8, "x") != ByteRingStatus::Cancelled ||
            buffer.read(1, output.data(), 1).status != ByteRingStatus::Cancelled)
            return false;
        latencies.push_back(
            std::chrono::duration<double, std::milli>(Clock::now() - start).count());
    }
    for (std::size_t i = 0; i < latencies.size(); ++i)
        std::cout << "[ MEASURE  ] cancel mode=" << i << " wake_ms=" << latencies[i] << '\n';
    return true;
}

bool reset_invalidates_old_waiters() {
    for (int mode = 0; mode != 3; ++mode) {
        ByteRingBuffer buffer({8, 6, 3});
        std::array<std::uint8_t, 8> output{};
        if (mode != 0 && put(buffer, 1, 0, "abcdefgh") != ByteRingStatus::Ok)
            return false;
        auto waiter = std::async(std::launch::async, [&]() -> ByteRingStatus {
            if (mode == 0)
                return buffer.read(1, output.data(), 1).status;
            if (mode == 1)
                return put(buffer, 1, 8, "old");
            return buffer.wait_for_production(1);
        });
        auto field = mode == 0   ? &ByteRingBufferStats::read_waiters
                     : mode == 1 ? &ByteRingBufferStats::write_waiters
                                 : &ByteRingBufferStats::producer_waiters;
        if (!await_waiter(buffer, field)) {
            buffer.cancel();
            return false;
        }
        const auto reset = buffer.reset(100);
        if (reset.status != ByteRingStatus::Ok || reset.generation != 2 ||
            waiter.wait_for(3s) != std::future_status::ready ||
            waiter.get() != ByteRingStatus::Stale ||
            put(buffer, 1, 0, "old") != ByteRingStatus::Stale ||
            put(buffer, 2, 100, "new") != ByteRingStatus::Ok)
            return false;
        const auto current = buffer.read(2, output.data(), output.size());
        if (current.status != ByteRingStatus::Data || current.bytes_read != 3 ||
            std::string(output.begin(), output.begin() + 3) != "new")
            return false;
    }
    return true;
}

bool finish_reset_cancel_races() {
    for (int iteration = 0; iteration < 64; ++iteration) {
        ByteRingBuffer buffer({8, 6, 3});
        if (put(buffer, 1, 0, "abcdefgh") != ByteRingStatus::Ok)
            return false;
        auto blocked_write =
            std::async(std::launch::async, [&] { return put(buffer, 1, 8, "old"); });
        auto blocked_permit =
            std::async(std::launch::async, [&] { return buffer.wait_for_production(1); });
        if (!await_waiter(buffer, &ByteRingBufferStats::write_waiters) ||
            !await_waiter(buffer, &ByteRingBufferStats::producer_waiters)) {
            buffer.cancel();
            return false;
        }
        std::promise<void> release;
        auto start = release.get_future().share();
        auto finishing = std::async(std::launch::async, [&] {
            start.wait();
            return buffer.finish(1);
        });
        auto resetting = std::async(std::launch::async, [&] {
            start.wait();
            return buffer.reset(100);
        });
        auto cancelling = std::async(std::launch::async, [&] {
            start.wait();
            buffer.cancel();
        });
        release.set_value();
        const auto finish_status = finishing.get();
        const auto reset_status = resetting.get().status;
        cancelling.get();
        const auto write_status = blocked_write.get();
        const auto permit_status = blocked_permit.get();
        const auto allowed = [](ByteRingStatus value) {
            return value == ByteRingStatus::Cancelled || value == ByteRingStatus::Stale ||
                   value == ByteRingStatus::Finished;
        };
        const auto stats = buffer.stats();
        std::array<std::uint8_t, 1> output{};
        if ((finish_status != ByteRingStatus::Ok && !allowed(finish_status)) ||
            (reset_status != ByteRingStatus::Ok && reset_status != ByteRingStatus::Cancelled) ||
            !allowed(write_status) || !allowed(permit_status) || stats.resident_bytes != 0 ||
            stats.unread_bytes != 0 ||
            buffer.read(stats.generation, output.data(), 1).status != ByteRingStatus::Cancelled ||
            buffer.reset(200).status != ByteRingStatus::Cancelled)
            return false;
    }
    return true;
}

bool serial_commit_and_stream_integrity() {
    ByteRingBuffer competing({128, 96, 32});
    auto left = std::async(std::launch::async, [&] { return put(competing, 1, 0, "AAAA"); });
    auto right = std::async(std::launch::async, [&] { return put(competing, 1, 0, "BBBB"); });
    const auto a = left.get();
    const auto b = right.get();
    if (!((a == ByteRingStatus::Ok && b == ByteRingStatus::InvalidOffset) ||
          (b == ByteRingStatus::Ok && a == ByteRingStatus::InvalidOffset)))
        return false;
    std::array<std::uint8_t, 4> initial{};
    const auto first = competing.read(1, initial.data(), initial.size());
    if (first.status != ByteRingStatus::Data || first.bytes_read != 4 ||
        (std::string(initial.begin(), initial.end()) != "AAAA" &&
         std::string(initial.begin(), initial.end()) != "BBBB"))
        return false;

    ByteRingBuffer stream({128, 96, 32});
    constexpr std::size_t blocks = 4096;
    constexpr std::size_t block_size = 37;
    std::atomic<bool> producer_ok{true};
    auto writer = std::async(std::launch::async, [&] {
        std::array<std::uint8_t, block_size> body{};
        for (std::size_t i = 0; i < blocks; ++i) {
            body.fill(static_cast<std::uint8_t>(i % 251));
            if (stream.wait_for_production(1) != ByteRingStatus::Ok ||
                stream.commit(1, i * block_size, body.data(), body.size()) != ByteRingStatus::Ok) {
                producer_ok = false;
                stream.cancel();
                return;
            }
        }
        stream.finish(1);
    });
    std::array<std::uint8_t, 43> output{};
    std::size_t consumed = 0;
    bool correct = true;
    while (true) {
        const auto next = stream.read(1, output.data(), output.size());
        if (next.status == ByteRingStatus::Eof)
            break;
        if (next.status != ByteRingStatus::Data) {
            correct = false;
            break;
        }
        for (std::size_t i = 0; i < next.bytes_read; ++i)
            correct = correct &&
                      output[i] == static_cast<std::uint8_t>(((consumed + i) / block_size) % 251);
        consumed += next.bytes_read;
    }
    if (!correct)
        stream.cancel();
    writer.get();
    const auto stats = stream.stats();
    std::cout << "[ CAPACITY ] configured=128 high=96 low=32 block=37 cycles=" << blocks
              << " peak_resident=" << stats.peak_resident_bytes
              << " peak_unread=" << stats.peak_unread_bytes << '\n';
    return correct && producer_ok && consumed == blocks * block_size &&
           stats.peak_resident_bytes <= 128 && stats.peak_unread_bytes <= 128;
}

// 成功提交会让同偏移的其他等待者失效，也必须通知它们。
bool commit_wakes_stale_offset_writers() {
    for (int iteration = 0; iteration < 64; ++iteration) {
        ByteRingBuffer buffer({8, 6, 3});
        if (put(buffer, 1, 0, "abcdefgh") != ByteRingStatus::Ok)
            return false;
        auto large = std::async(std::launch::async, [&] { return put(buffer, 1, 8, "ijkl"); });
        auto small = std::async(std::launch::async, [&] { return put(buffer, 1, 8, "ij"); });
        if (!await_waiter(buffer, &ByteRingBufferStats::write_waiters, 2)) {
            buffer.cancel();
            return false;
        }
        std::array<std::uint8_t, 8> output{};
        const auto first = buffer.read(1, output.data(), 2);
        if (first.status != ByteRingStatus::Data || first.bytes_read != 2 ||
            small.wait_for(3s) != std::future_status::ready) {
            buffer.cancel();
            return false;
        }
        const auto committed = small.get();
        if (committed != ByteRingStatus::Ok || large.wait_for(3s) != std::future_status::ready) {
            std::cerr << "offset waiter was not woken after commit, iteration=" << iteration
                      << '\n';
            buffer.cancel();
            return false;
        }
        if (large.get() != ByteRingStatus::InvalidOffset)
            return false;
        const auto remaining = buffer.read(1, output.data(), output.size());
        if (remaining.status != ByteRingStatus::Data || remaining.bytes_read != 8 ||
            std::string(output.begin(), output.end()) != "cdefghij")
            return false;
    }
    return true;
}

bool finish_and_error_wake_waiters() {
    for (const bool failed : {false, true}) {
        const auto error = std::make_error_code(std::errc::io_error);
        ByteRingBuffer empty({8, 6, 3});
        std::array<std::uint8_t, 8> output{};
        auto reader = std::async(std::launch::async,
                                 [&] { return empty.read(1, output.data(), output.size()); });
        if (!await_waiter(empty, &ByteRingBufferStats::read_waiters)) {
            empty.cancel();
            return false;
        }
        if (failed)
            empty.fail(1, error);
        else
            empty.finish(1);
        if (reader.wait_for(3s) != std::future_status::ready) {
            empty.cancel();
            return false;
        }
        const auto read_result = reader.get();
        if (read_result.status != (failed ? ByteRingStatus::Error : ByteRingStatus::Eof) ||
            read_result.bytes_read != 0 || (failed && read_result.error != error))
            return false;

        ByteRingBuffer full({8, 6, 3});
        if (put(full, 1, 0, "abcdefgh") != ByteRingStatus::Ok)
            return false;
        auto writer = std::async(std::launch::async, [&] { return put(full, 1, 8, "x"); });
        auto producer = std::async(std::launch::async, [&] { return full.wait_for_production(1); });
        if (!await_waiter(full, &ByteRingBufferStats::write_waiters) ||
            !await_waiter(full, &ByteRingBufferStats::producer_waiters)) {
            full.cancel();
            return false;
        }
        if (failed)
            full.fail(1, error);
        else
            full.finish(1);
        if (writer.wait_for(3s) != std::future_status::ready ||
            producer.wait_for(3s) != std::future_status::ready) {
            full.cancel();
            return false;
        }
        const auto expected = failed ? ByteRingStatus::Error : ByteRingStatus::Finished;
        if (writer.get() != expected || producer.get() != expected ||
            full.read(1, output.data(), output.size()).bytes_read != 8 ||
            std::string(output.begin(), output.end()) != "abcdefgh")
            return false;
        const auto terminal = full.read(1, output.data(), 1);
        if (terminal.status != (failed ? ByteRingStatus::Error : ByteRingStatus::Eof) ||
            (failed && terminal.error != error) || full.reset(100).status != ByteRingStatus::Ok)
            return false;
    }
    return true;
}

bool configurable_capacity_and_large_offsets() {
    ByteRingBuffer odd({7, 5, 2});
    const auto origin = std::numeric_limits<std::uint64_t>::max() - 1024;
    const auto reset = odd.reset(origin);
    std::array<std::uint8_t, 7> output{};
    for (std::uint64_t i = 0; i < 128; ++i) {
        std::array<std::uint8_t, 7> input{};
        input.fill(static_cast<std::uint8_t>(i));
        if (odd.commit(reset.generation, origin + i * input.size(), input.data(), input.size()) !=
                ByteRingStatus::Ok ||
            odd.read(reset.generation, output.data(), output.size()).bytes_read != output.size() ||
            output != input)
            return false;
    }
    if (odd.stats().peak_resident_bytes != 7 || odd.stats().peak_unread_bytes != 7)
        return false;

    ByteRingBuffer standard;
    constexpr std::size_t block_size = 512U * 1024U;
    constexpr std::size_t resident_blocks = 16;
    constexpr std::size_t additional_blocks = 32;
    std::vector<std::uint8_t> input(block_size);
    std::vector<std::uint8_t> received(block_size);
    for (std::size_t i = 0; i < resident_blocks + additional_blocks; ++i) {
        if (i >= resident_blocks) {
            const auto old_value = static_cast<std::uint8_t>(i - resident_blocks);
            const auto read_result = standard.read(1, received.data(), received.size());
            if (read_result.status != ByteRingStatus::Data ||
                read_result.bytes_read != block_size ||
                !std::all_of(received.begin(), received.end(),
                             [old_value](auto value) { return value == old_value; }))
                return false;
        }
        std::fill(input.begin(), input.end(), static_cast<std::uint8_t>(i));
        if (standard.commit(1, i * block_size, input.data(), input.size()) != ByteRingStatus::Ok)
            return false;
    }
    standard.finish(1);
    for (std::size_t i = additional_blocks; i < additional_blocks + resident_blocks; ++i) {
        const auto result = standard.read(1, received.data(), received.size());
        if (result.status != ByteRingStatus::Data || result.bytes_read != block_size ||
            !std::all_of(received.begin(), received.end(),
                         [i](auto value) { return value == static_cast<std::uint8_t>(i); }))
            return false;
    }
    const auto stats = standard.stats();
    const auto capacity = ByteRingBufferConfig{}.capacity;
    std::cout << "[ CAPACITY ] configured=" << capacity
              << " high=6291456 low=3145728 block=" << block_size
              << " cycles=48 peak_resident=" << stats.peak_resident_bytes
              << " peak_unread=" << stats.peak_unread_bytes << '\n';
    return standard.read(1, received.data(), received.size()).status == ByteRingStatus::Eof &&
           stats.peak_resident_bytes == capacity && stats.peak_unread_bytes == capacity;
}

} // 匿名命名空间

bool seek_preserves_window_and_invalidates_old_generation() {
    ByteRingBuffer ring({12, 8, 4});
    if (put(ring, 1, 0, "abcd") != ByteRingStatus::Ok ||
        put(ring, 1, 4, "efgh") != ByteRingStatus::Ok)
        return false;
    const auto hit = ring.reposition_if_resident(4, 7, 5);
    if (hit.status != ByteRingStatus::Ok || hit.generation != 2 ||
        ring.commit(1, 8, reinterpret_cast<const std::uint8_t*>("ijkl"), 4) !=
            ByteRingStatus::Stale)
        return false;
    std::array<std::uint8_t, 3> output{};
    const auto read = ring.read(2, output.data(), output.size());
    if (read.status != ByteRingStatus::Data || read.bytes_read != 3 ||
        std::string(output.begin(), output.end()) != "fgh")
        return false;
    if (put(ring, 2, 8, "ijkl") != ByteRingStatus::Ok ||
        ring.reposition_if_resident(0, 3, 1).status != ByteRingStatus::Ok)
        return false;
    std::array<std::uint8_t, 4> consumed{};
    if (ring.read(3, consumed.data(), consumed.size()).bytes_read != 4 ||
        std::string(consumed.begin(), consumed.end()) != "bcde")
        return false;
    if (put(ring, 3, 12, "mnop") != ByteRingStatus::Ok ||
        ring.reposition_if_resident(0, 3, 1).status != ByteRingStatus::InvalidOffset ||
        ring.stats().peak_resident_bytes > 12)
        return false;
    const auto eof = ring.reposition_at_end(16);
    return eof.status == ByteRingStatus::Ok && eof.generation == 4 &&
           ring.finish(eof.generation) == ByteRingStatus::Ok &&
           ring.read(eof.generation, output.data(), 1).status == ByteRingStatus::Eof;
}

bool seek_skip_waits_and_wakes() {
    ByteRingBuffer ring({8, 6, 2});
    const auto start = ring.reset(100);
    std::atomic<ByteRingStatus> outcome{ByteRingStatus::InvalidArgument};
    std::thread waiting([&] { outcome.store(ring.skip_to(start.generation, 102)); });
    if (!await_waiter(ring, &ByteRingBufferStats::read_waiters)) {
        ring.cancel(); waiting.join(); return false;
    }
    if (put(ring, start.generation, 100, "abcd") != ByteRingStatus::Ok) {
        ring.cancel(); waiting.join(); return false;
    }
    waiting.join();
    std::array<std::uint8_t, 2> output{};
    if (outcome != ByteRingStatus::Ok ||
        ring.read(start.generation, output.data(), 2).bytes_read != 2 ||
        std::string(output.begin(), output.end()) != "cd")
        return false;
    const auto second = ring.reset(200);
    std::thread stale([&] { outcome.store(ring.skip_to(second.generation, 202)); });
    if (!await_waiter(ring, &ByteRingBufferStats::read_waiters)) {
        ring.cancel(); stale.join(); return false;
    }
    ring.reset(300);
    stale.join();
    if (outcome != ByteRingStatus::Stale)
        return false;
    const auto third = ring.stats().generation;
    std::thread failed([&] { outcome.store(ring.skip_to(third, 302)); });
    if (!await_waiter(ring, &ByteRingBufferStats::read_waiters)) {
        ring.cancel(); failed.join(); return false;
    }
    ring.fail(third, std::make_error_code(std::errc::io_error));
    failed.join();
    return outcome == ByteRingStatus::Error;
}

int main() {
    const miniav::test::TestCase tests[] = {
        {"invalid configuration and defaults", invalid_config_and_defaults},
        {"history, watermarks and capacity", history_watermarks_and_capacity},
        {"wrap and rejected commits", wrap_and_rejected_commits},
        {"full writer and finish", full_writer_and_finish},
        {"empty read, finish, error and reset", empty_read_finish_error_and_reset},
        {"cancel wakes every wait type", cancel_wakes_all_wait_types},
        {"reset invalidates old waiters", reset_invalidates_old_waiters},
        {"finish reset cancel races", finish_reset_cancel_races},
        {"serial commits and stream integrity", serial_commit_and_stream_integrity},
        {"commit wakes obsolete offset writers", commit_wakes_stale_offset_writers},
        {"finish and error wake every wait type", finish_and_error_wake_waiters},
        {"configurable capacity and large offsets", configurable_capacity_and_large_offsets},
        {"seek preserves window and invalidates generation", seek_preserves_window_and_invalidates_old_generation},
        {"seek skip waits and wakes", seek_skip_waits_and_wakes},
    };
    return miniav::test::run_test_cases("byte_ring_buffer", tests);
}
