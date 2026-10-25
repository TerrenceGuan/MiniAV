#include "Media/DataSource/HttpChunkScheduler.h"
#include "Tests/Support/FakeRangeService.h"
#include "Tests/Support/TestRunner.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <thread>

namespace {
HttpDataSourceConfig config(std::size_t workers) {
    HttpDataSourceConfig value;
    value.ring = {64, 48, 16};
    value.chunk_bytes = 4;
    value.download_workers = workers;
    return value;
}

std::shared_ptr<miniav::test::FakeRangeService> service() {
    auto value = std::make_shared<miniav::test::FakeRangeService>();
    value->bytes.resize(100);
    value->chunk_bytes = 4;
    for (std::size_t i = 0; i < value->bytes.size(); ++i)
        value->bytes[i] = static_cast<std::uint8_t>(i);
    return value;
}

template<class Predicate> bool wait_until(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::yield();
    }
    return false;
}

bool worker_counts_and_budget() {
    for (std::size_t workers : {1U, 2U, 4U}) {
        auto fake = service();
        for (std::uint64_t i = 1; i <= 4; ++i)
            fake->blocked.insert(i);
        ByteRingBuffer ring(config(workers).ring);
        HttpChunkScheduler scheduler(ring, config(workers),
                                     miniav::test::fake_range_factory(fake));
        if (!scheduler.open("http://example.test/video") ||
            !fake->wait_requests(workers + 1))
            return false;
        const auto stats = scheduler.stats();
        const bool good = stats.active_gets_peak == workers &&
                          stats.slots_peak == workers &&
                          stats.reserved_body_peak == workers * 4 &&
                          stats.issued == workers + 1 &&
                          fake->peak_active == workers;
        std::cout << "[ WORKERS ] W=" << workers << " gets=" << stats.active_gets_peak
                  << " slots=" << stats.slots_peak << " body="
                  << stats.reserved_body_peak << '\n';
        scheduler.cancel();
        if (!good)
            return false;
    }
    return true;
}

bool later_ready_does_not_jump_head() {
    auto fake = service();
    fake->blocked.insert(1);
    ByteRingBuffer ring(config(2).ring);
    HttpChunkScheduler scheduler(ring, config(2), miniav::test::fake_range_factory(fake));
    if (!scheduler.open("http://example.test/video") || !fake->wait_requests(3))
        return false;
    // 等待后片确实完成，而不是依靠固定延迟猜测。
    const bool ready = wait_until([&] { return scheduler.stats().completed >= 2; });
    const auto waiting = scheduler.stats();
    const auto before = ring.stats();
    if (!ready || waiting.issued != 3 || waiting.slots_in_use != 2 ||
        waiting.ready_body_bytes != 4 || before.end != 4) {
        scheduler.cancel();
        return false;
    }
    fake->release(1);
    std::uint8_t output[12]{};
    std::size_t read = 0;
    while (read < sizeof(output)) {
        const auto result = ring.read(1, output + read, sizeof(output) - read);
        if (result.status != ByteRingStatus::Data) {
            scheduler.cancel();
            return false;
        }
        read += result.bytes_read;
        scheduler.note_read();
    }
    const bool ordered = std::equal(output, output + sizeof(output), fake->bytes.begin()) &&
                         ring.stats().end >= 12;
    scheduler.cancel();
    return ordered;
}

bool cancel_during_first_request() {
    auto fake = service();
    fake->blocked.insert(0);
    ByteRingBuffer ring(config(2).ring);
    HttpChunkScheduler scheduler(ring, config(2), miniav::test::fake_range_factory(fake));
    bool opened = true;
    std::thread opening([&] { opened = scheduler.open("http://example.test/video"); });
    if (!fake->wait_requests(1)) {
        scheduler.cancel();
        opening.join();
        return false;
    }
    scheduler.cancel();
    opening.join();
    return !opened && scheduler.cancelled() && ring.stats().resident_bytes == 0;
}

bool cancel_credit_and_commit_waits() {
    {
        auto fake = service();
        fake->blocked.insert(1);
        ByteRingBuffer ring(config(2).ring);
        HttpChunkScheduler scheduler(ring, config(2),
                                     miniav::test::fake_range_factory(fake));
        if (!scheduler.open("http://example.test/video") || !fake->wait_requests(3))
            return false;
        const bool waiting = wait_until([&] {
            return scheduler.stats().credit_waiters == 1;
        });
        std::cout << "[ CREDIT ] waiting=" << waiting << " slots="
                  << scheduler.stats().slots_in_use << " issued="
                  << scheduler.stats().issued << '\n';
        scheduler.cancel();
        if (!waiting || scheduler.stats().slots_in_use != 0)
            return false;
    }
    {
        auto fake = service();
        fake->blocked.insert(1);
        fake->blocked.insert(2);
        auto value = config(2);
        value.ring = {8, 6, 2};
        ByteRingBuffer ring(value.ring);
        HttpChunkScheduler scheduler(ring, value,
                                     miniav::test::fake_range_factory(fake));
        if (!scheduler.open("http://example.test/video") || !fake->wait_requests(3))
            return false;
        fake->release(1);
        const bool first_committed = wait_until([&] { return ring.stats().end == 8; });
        fake->release(2);
        const bool waiting = wait_until([&] { return ring.stats().write_waiters == 1; });
        std::cout << "[ COMMIT WAIT ] first=" << first_committed << " waiting="
                  << waiting << " end=" << ring.stats().end << " issued="
                  << scheduler.stats().issued << '\n';
        scheduler.cancel();
        if (!first_committed || !waiting || scheduler.stats().slots_in_use != 0)
            return false;
    }
    return true;
}

bool concurrent_cancel_and_partial_start() {
    {
        auto fake = service();
        fake->blocked.insert(1);
        ByteRingBuffer ring(config(2).ring);
        HttpChunkScheduler scheduler(ring, config(2),
                                     miniav::test::fake_range_factory(fake));
        if (!scheduler.open("http://example.test/video") || !fake->wait_requests(2))
            return false;
        std::thread first([&] { scheduler.cancel(); });
        std::thread second([&] { scheduler.cancel(); });
        first.join();
        second.join();
        if (!scheduler.cancelled() || scheduler.stats().slots_in_use != 0)
            return false;
    }
    {
        auto fake = service();
        std::atomic<int> starts{0};
        HttpChunkScheduler::WorkerLauncher launcher = [&](std::function<void()> run) {
            if (++starts == 2)
                throw std::runtime_error("injected thread creation failure");
            return std::thread(std::move(run));
        };
        ByteRingBuffer ring(config(2).ring);
        HttpChunkScheduler scheduler(ring, config(2),
                                     miniav::test::fake_range_factory(fake), launcher);
        if (scheduler.open("http://example.test/video") || starts != 2 ||
            scheduler.stats().slots_in_use != 0 ||
            scheduler.last_failure().error != HttpRangeError::TransportError)
            return false;
    }
    return true;
}
}

int main() {
    const miniav::test::TestCase tests[] = {
        {"worker_counts_and_budget", worker_counts_and_budget},
        {"later_ready_does_not_jump_head", later_ready_does_not_jump_head},
        {"cancel_during_first_request", cancel_during_first_request},
        {"cancel_credit_and_commit_waits", cancel_credit_and_commit_waits},
        {"concurrent_cancel_and_partial_start", concurrent_cancel_and_partial_start}};
    return miniav::test::run_test_cases("http_chunk_scheduler", tests);
}
