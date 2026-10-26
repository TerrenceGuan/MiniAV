#include "Media/DataSource/HttpDataSource.h"
#include "Tests/Support/FakeRangeService.h"
#include "Tests/Support/TestRunner.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace {
HttpDataSourceConfig config(std::size_t capacity = 16, std::size_t workers = 1) {
    HttpDataSourceConfig value;
    value.ring = {capacity, capacity * 3 / 4, capacity / 4};
    value.chunk_bytes = 4;
    value.download_workers = workers;
    return value;
}

std::shared_ptr<miniav::test::FakeRangeService> service(std::size_t count) {
    auto result = std::make_shared<miniav::test::FakeRangeService>();
    result->chunk_bytes = 4;
    result->bytes.resize(count);
    for (std::size_t i = 0; i < count; ++i)
        result->bytes[i] = static_cast<std::uint8_t>(i);
    return result;
}

bool read_byte(HttpDataSource& source, std::uint8_t expected) {
    std::uint8_t value = 0;
    const auto result = source.read(&value, 1);
    return result.status == DataSourceReadStatus::Data && result.bytes_read == 1 &&
           value == expected;
}

template<class Predicate> bool eventually(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate())
            return true;
        std::this_thread::yield();
    }
    return false;
}

bool positions_eof_and_invalid_do_not_move() {
    auto fake = service(12);
    HttpDataSource source(config(), miniav::test::fake_range_factory(fake));
    if (source.seek(0, SeekOrigin::Begin).error != std::errc::bad_file_descriptor ||
        source.open("http://example.test/video").status != DataSourceOperationStatus::Success ||
        !read_byte(source, 0) || !read_byte(source, 1) || !read_byte(source, 2))
        return false;
    const auto before = source.scheduler_stats().issued;
    if (source.seek(0, SeekOrigin::Current).status != DataSourceOperationStatus::Success ||
        source.scheduler_stats().issued != before ||
        source.seek(0, static_cast<SeekOrigin>(99)).error != std::errc::invalid_argument ||
        source.seek(std::numeric_limits<std::int64_t>::min(), SeekOrigin::Current).error !=
            std::errc::result_out_of_range ||
        source.seek(13, SeekOrigin::Begin).error != std::errc::result_out_of_range ||
        !read_byte(source, 3))
        return false;
    if (source.seek(2, SeekOrigin::Current).status != DataSourceOperationStatus::Success ||
        !read_byte(source, 6) ||
        source.seek(-1, SeekOrigin::End).status != DataSourceOperationStatus::Success ||
        !read_byte(source, 11) ||
        source.read(nullptr, 0).status != DataSourceReadStatus::Data ||
        source.seek(0, SeekOrigin::End).status != DataSourceOperationStatus::Success)
        return false;
    std::uint8_t output = 0;
    if (source.read(&output, 1).status != DataSourceReadStatus::Eof ||
        source.seek(0, SeekOrigin::Begin).status != DataSourceOperationStatus::Success ||
        !read_byte(source, 0))
        return false;
    std::cout << "[ SEEK POSITION ] issued=" << source.scheduler_stats().issued
              << " seeks=" << source.scheduler_stats().seeks << '\n';
    return true;
}

bool cold_seek_aligns_and_old_request_cannot_publish() {
    auto fake = service(40);
    fake->blocked.insert(1);
    HttpDataSource source(config(), miniav::test::fake_range_factory(fake));
    if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success ||
        !fake->wait_requests(2) ||
        source.seek(22, SeekOrigin::Begin).status != DataSourceOperationStatus::Success ||
        !fake->wait_requests(3))
        return false;
    for (std::uint8_t i = 22; i < 27; ++i)
        if (!read_byte(source, i))
            return false;
    const auto stats = source.scheduler_stats();
    const auto ring = source.ring_stats();
    std::lock_guard<std::mutex> lock(fake->mutex);
    const bool aligned = std::any_of(fake->attempts.begin(), fake->attempts.end(),
        [](const auto& attempt) {
            return attempt.number == 5 && attempt.first == 20 && attempt.last == 23;
        });
    std::cout << "[ SEEK COLD ] requests=" << fake->attempts.size()
              << " old_attempts=" << fake->attempt_counts[1]
              << " new_first=20-23 ring_base=" << ring.base
              << " ring_end=" << ring.end << " slots_peak=" << stats.slots_peak << '\n';
    return aligned && fake->attempt_counts[1] == 1 && stats.failed == 0 &&
           stats.seeks == 1 && stats.slots_peak <= 1 &&
           stats.reserved_body_peak <= 4 && ring.peak_resident_bytes <= 16;
}

bool warm_seek_counts_consumed_chunks_only() {
    auto fake = service(12);
    HttpDataSource source(config(), miniav::test::fake_range_factory(fake));
    if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success ||
        !fake->wait_requests(3) ||
        !eventually([&] { return source.fully_resident(2); }))
        return false;
    const auto issued = source.scheduler_stats().issued;
    if (source.seek(5, SeekOrigin::Begin).status != DataSourceOperationStatus::Success ||
        !read_byte(source, 5) || !read_byte(source, 6))
        return false;
    auto stats = source.scheduler_stats();
    if (stats.issued != issued || stats.cache_hit_seeks != 1 ||
        stats.reused_chunks != 1 || stats.avoided_requests != 1 ||
        stats.avoided_download_bytes != 4)
        return false;
    if (source.seek(5, SeekOrigin::Begin).status != DataSourceOperationStatus::Success ||
        !read_byte(source, 5))
        return false;
    stats = source.scheduler_stats();
    std::cout << "[ SEEK HIT ] issued=" << stats.issued
              << " hits=" << stats.cache_hit_seeks
              << " reused=" << stats.reused_chunks
              << " avoided_bytes=" << stats.avoided_download_bytes << '\n';
    return stats.issued == issued && stats.cache_hit_seeks == 2 &&
           stats.reused_chunks == 2 && stats.avoided_requests == 2 &&
           stats.avoided_download_bytes == 8;
}

bool partially_evicted_chunk_is_downloaded_again() {
    auto fake = service(24);
    HttpDataSource source(config(8), miniav::test::fake_range_factory(fake));
    if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success ||
        !fake->wait_requests(2))
        return false;
    for (std::uint8_t i = 0; i < 6; ++i)
        if (!read_byte(source, i))
            return false;
    if (!fake->wait_requests(3) ||
        !eventually([&] { return source.ring_stats().base >= 4; }) ||
        source.fully_resident(0) ||
        source.seek(1, SeekOrigin::Begin).status != DataSourceOperationStatus::Success ||
        !read_byte(source, 1))
        return false;
    const auto stats = source.scheduler_stats();
    std::lock_guard<std::mutex> lock(fake->mutex);
    std::cout << "[ SEEK EVICT ] chunk0_gets=" << fake->attempt_counts[0]
              << " cache_hits=" << stats.cache_hit_seeks << '\n';
    return fake->attempt_counts[0] == 2 && stats.cache_hit_seeks == 0 &&
           stats.reserved_body_peak <= 4 && source.ring_stats().peak_resident_bytes <= 8;
}

bool seek_aborts_backoff_without_erasing_failure_count() {
    auto fake = service(40);
    fake->outcomes[1] = {miniav::test::FakeRangeOutcome::Timeout};
    auto value = config();
    value.retry.initial_backoff = std::chrono::seconds(2);
    value.retry.max_backoff = std::chrono::seconds(2);
    HttpDataSource source(value, miniav::test::fake_range_factory(fake));
    if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success ||
        !eventually([&] { return source.scheduler_stats().retry_waiters == 1; }) ||
        source.scheduler_stats().consecutive_failures_current != 1 ||
        source.seek(21, SeekOrigin::Begin).status != DataSourceOperationStatus::Success ||
        !read_byte(source, 21))
        return false;
    const auto stats = source.scheduler_stats();
    std::lock_guard<std::mutex> lock(fake->mutex);
    std::cout << "[ SEEK BACKOFF ] old_gets=" << fake->attempt_counts[1]
              << " failures=" << stats.retryable_failures
              << " current=" << stats.consecutive_failures_current << '\n';
    return fake->attempt_counts[1] == 1 && stats.retryable_failures == 1 &&
           stats.consecutive_failures_current == 0 && stats.failed == 0;
}

bool terminal_failure_cannot_be_hidden_by_seek() {
    auto fake = service(12);
    fake->fail_404.insert(1);
    HttpDataSource source(config(), miniav::test::fake_range_factory(fake));
    if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success)
        return false;
    if (!eventually([&] { return source.last_failure().terminal_reason ==
                            HttpTerminalReason::Permanent; }))
        return false;
    const auto failure = source.last_failure();
    const auto issued = source.scheduler_stats().issued;
    return source.seek(8, SeekOrigin::Begin).error ==
               std::errc::no_such_file_or_directory &&
           source.last_failure().number == failure.number &&
           source.last_failure().terminal_reason == failure.terminal_reason &&
           source.scheduler_stats().issued == issued;
}

bool old_ready_and_blocked_commit_are_discarded() {
    for (const bool blocked_commit : {false, true}) {
        auto fake = service(40);
        fake->blocked.insert(1);
        if (blocked_commit)
            fake->blocked.insert(2);
        HttpDataSource source(config(8, 2), miniav::test::fake_range_factory(fake));
        if (source.open("http://example.test/video").status !=
                DataSourceOperationStatus::Success || !fake->wait_requests(3))
            return false;
        if (blocked_commit) {
            fake->release(1);
            fake->release(2);
            if (!eventually([&] { return source.ring_stats().write_waiters == 1; }))
                return false;
        } else if (!eventually([&] { return source.scheduler_stats().ready_body_bytes == 4; })) {
            return false;
        }
        if (source.seek(21, SeekOrigin::Begin).status != DataSourceOperationStatus::Success ||
            !read_byte(source, 21) || !read_byte(source, 22))
            return false;
        const auto stats = source.scheduler_stats();
        const auto ring = source.ring_stats();
        std::cout << "[ SEEK OLD ] blocked_commit=" << blocked_commit
                  << " ring_base=" << ring.base << " ready=" << stats.ready_body_bytes
                  << " reserved=" << stats.reserved_body_bytes
                  << " failed=" << stats.failed << '\n';
        if (ring.base != 20 || stats.failed != 0 || stats.slots_peak > 2 ||
            stats.reserved_body_peak > 8 || ring.peak_resident_bytes > 8 ||
            stats.ready_body_bytes > 8)
            return false;
    }
    return true;
}

bool cancel_racing_seek_joins_once() {
    for (int round = 0; round < 32; ++round) {
        auto fake = service(40);
        fake->blocked.insert(1);
        fake->blocked.insert(5);
        HttpDataSource source(config(), miniav::test::fake_range_factory(fake));
        if (source.open("http://example.test/video").status !=
                DataSourceOperationStatus::Success || !fake->wait_requests(2))
            return false;
        DataSourceOperationResult result;
        std::thread seeker([&] { result = source.seek(21, SeekOrigin::Begin); });
        source.cancel();
        seeker.join();
        source.cancel();
        const auto stats = source.scheduler_stats();
        if (result.status != DataSourceOperationStatus::Success &&
            result.status != DataSourceOperationStatus::Cancelled)
            return false;
        if (source.size().status != DataSourceSizeStatus::Cancelled ||
            stats.slots_in_use != 0 || stats.active_gets != 0 ||
            stats.reserved_body_bytes != 0)
            return false;
    }
    std::cout << "[ SEEK CANCEL ] rounds=32 remaining_slots=0\n";
    return true;
}

bool consecutive_failures_survive_seek() {
    auto fake = service(40);
    fake->outcomes[1] = {miniav::test::FakeRangeOutcome::Timeout};
    fake->outcomes[5] = {miniav::test::FakeRangeOutcome::Timeout};
    auto value = config();
    value.retry.initial_backoff = std::chrono::seconds(2);
    value.retry.max_backoff = std::chrono::seconds(2);
    value.retry.consecutive_failure_limit = 2;
    HttpDataSource source(value, miniav::test::fake_range_factory(fake));
    if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success ||
        !eventually([&] { return source.scheduler_stats().retry_waiters == 1; }) ||
        source.seek(21, SeekOrigin::Begin).status != DataSourceOperationStatus::Success)
        return false;
    std::uint8_t output = 0;
    const auto read = source.read(&output, 1);
    const auto failure = source.last_failure();
    const auto stats = source.scheduler_stats();
    std::lock_guard<std::mutex> lock(fake->mutex);
    std::cout << "[ SEEK LIMIT ] old_gets=" << fake->attempt_counts[1]
              << " new_gets=" << fake->attempt_counts[5]
              << " consecutive=" << stats.consecutive_failures_current << '\n';
    return read.status == DataSourceReadStatus::Error &&
           failure.terminal_reason == HttpTerminalReason::ConsecutiveLimit &&
           failure.number == 5 && failure.attempts == 1 &&
           fake->attempt_counts[1] == 1 && fake->attempt_counts[5] == 1 &&
           stats.consecutive_failures_current == 2;
}

bool immediate_network_failure_after_seek_is_read_error() {
    auto fake = service(40);
    fake->fail_404.insert(5);
    HttpDataSource source(config(), miniav::test::fake_range_factory(fake));
    if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success ||
        source.seek(21, SeekOrigin::Begin).status != DataSourceOperationStatus::Success)
        return false;
    std::uint8_t output = 0;
    const auto read = source.read(&output, 1);
    return read.status == DataSourceReadStatus::Error &&
           read.error == std::errc::no_such_file_or_directory &&
           source.last_failure().number == 5 &&
           source.last_failure().terminal_reason == HttpTerminalReason::Permanent;
}

bool seek_worker_start_failure_cleans_up() {
    auto fake = service(40);
    ByteRingBuffer ring({16, 12, 4});
    auto value = config();
    std::size_t launched = 0;
    HttpChunkScheduler scheduler(ring, value, miniav::test::fake_range_factory(fake),
        [&](std::function<void()> run) -> std::thread {
            if (++launched == 2)
                throw std::runtime_error("injected seek worker launch failure");
            return std::thread(std::move(run));
        });
    if (!scheduler.open("http://example.test/video"))
        return false;
    const auto seek = scheduler.seek_to(21);
    const auto failure = scheduler.last_failure();
    const auto stats = scheduler.stats();
    scheduler.cancel();
    return seek.status == HttpSeekStatus::Error && launched == 2 &&
           failure.terminal_reason == HttpTerminalReason::Internal &&
           stats.failed == 1 && stats.slots_in_use == 0 &&
           stats.active_gets == 0 && stats.reserved_body_bytes == 0;
}
} // namespace

int main() {
    const miniav::test::TestCase cases[] = {
        {"positions eof and invalid do not move", positions_eof_and_invalid_do_not_move},
        {"cold seek aligns and old request cannot publish", cold_seek_aligns_and_old_request_cannot_publish},
        {"warm seek counts consumed chunks only", warm_seek_counts_consumed_chunks_only},
        {"partially evicted chunk is downloaded again", partially_evicted_chunk_is_downloaded_again},
        {"seek aborts backoff without erasing failure count", seek_aborts_backoff_without_erasing_failure_count},
        {"terminal failure cannot be hidden by seek", terminal_failure_cannot_be_hidden_by_seek},
        {"old ready and blocked commit are discarded", old_ready_and_blocked_commit_are_discarded},
        {"cancel racing seek joins once", cancel_racing_seek_joins_once},
        {"consecutive failures survive seek", consecutive_failures_survive_seek},
        {"immediate network failure after seek is read error", immediate_network_failure_after_seek_is_read_error},
        {"seek worker start failure cleans up", seek_worker_start_failure_cleans_up},
    };
    return miniav::test::run_test_cases("http_seek", cases);
}
