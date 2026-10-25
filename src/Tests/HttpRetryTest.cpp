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
#include <thread>
#include <vector>

namespace {
using miniav::test::FakeRangeOutcome;
using miniav::test::FakeRangeService;

HttpDataSourceConfig config(std::size_t workers = 1) {
    HttpDataSourceConfig result;
    result.ring = {16, 12, 4};
    result.chunk_bytes = 4;
    result.download_workers = workers;
    return result;
}

std::shared_ptr<FakeRangeService> service(std::size_t size) {
    auto result = std::make_shared<FakeRangeService>();
    result->chunk_bytes = 4;
    for (std::size_t i = 0; i < size; ++i)
        result->bytes.push_back(static_cast<std::uint8_t>(i));
    return result;
}

bool read_all(HttpDataSource& source, std::vector<std::uint8_t>& output) {
    std::uint8_t bytes[3]{};
    for (;;) {
        const auto result = source.read(bytes, sizeof(bytes));
        if (result.status == DataSourceReadStatus::Eof)
            return true;
        if (result.status != DataSourceReadStatus::Data || result.bytes_read == 0)
            return false;
        output.insert(output.end(), bytes, bytes + result.bytes_read);
    }
}

template<class Predicate> bool wait_until(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::yield();
    }
    return false;
}

bool recovery_same_ranges_and_budget() {
    auto fake = service(12);
    fake->outcomes[0] = {FakeRangeOutcome::Timeout, FakeRangeOutcome::Success};
    fake->outcomes[1] = {FakeRangeOutcome::ShortBody, FakeRangeOutcome::Success};
    fake->outcomes[2] = {FakeRangeOutcome::ConnectionError, FakeRangeOutcome::Success};
    HttpDataSource source(config(), miniav::test::fake_range_factory(fake));
    if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success)
        return false;
    std::vector<std::uint8_t> received;
    if (!read_all(source, received) || received != fake->bytes)
        return false;
    const auto stats = source.scheduler_stats();
    const auto ring = source.ring_stats();
    std::vector<miniav::test::FakeRangeAttempt> attempts;
    {
        std::lock_guard<std::mutex> lock(fake->mutex);
        attempts = fake->attempts;
    }
    if (attempts.size() != 6 || stats.issued != 6 || stats.logical_claims != 3 ||
        stats.retry_attempts != 3 || stats.retryable_failures != 3 ||
        stats.consecutive_failures_current != 0 || stats.committed != 3 ||
        stats.slots_peak > 1 || stats.reserved_body_peak > 4 ||
        ring.peak_resident_bytes > 16 || source.last_failure().terminal_reason !=
                                                 HttpTerminalReason::None)
        return false;
    for (std::size_t i = 0; i < 6; i += 2) {
        if (attempts[i].number != i / 2 || attempts[i + 1].number != i / 2 ||
            attempts[i].first != attempts[i + 1].first ||
            attempts[i].last != attempts[i + 1].last ||
            attempts[i + 1].attempt != 2)
            return false;
        const auto delay = std::chrono::duration_cast<std::chrono::milliseconds>(
            attempts[i + 1].started - attempts[i].started).count();
        std::cout << "[ RETRY ] chunk=" << i / 2 << " range="
                  << attempts[i].first << '-' << attempts[i].last
                  << " delay_ms=" << delay << '\n';
        if (delay < 80 || delay > 1000)
            return false;
    }
    return true;
}

bool permanent_and_prefix() {
    {
        auto fake = service(8);
        fake->outcomes[0] = {FakeRangeOutcome::Forbidden};
        HttpDataSource source(config(), miniav::test::fake_range_factory(fake));
        if (source.open("http://example.test/video").status != DataSourceOperationStatus::Error ||
            source.last_failure().terminal_reason != HttpTerminalReason::Permanent ||
            source.last_failure().attempts != 1 || source.scheduler_stats().issued != 1)
            return false;
    }
    {
        auto fake = service(8);
        fake->fail_404.insert(1);
        HttpDataSource source(config(), miniav::test::fake_range_factory(fake));
        if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success)
            return false;
        std::uint8_t bytes[8]{};
        const auto prefix = source.read(bytes, sizeof(bytes));
        const auto terminal = source.read(bytes + 4, 4);
        const auto failure = source.last_failure();
        if (prefix.status != DataSourceReadStatus::Data || prefix.bytes_read != 4 ||
            !std::equal(bytes, bytes + 4, fake->bytes.begin()) ||
            terminal.status != DataSourceReadStatus::Error ||
            failure.error != HttpRangeError::NotFound || failure.http_status != 404 ||
            failure.number != 1 || failure.first != 4 || failure.last != 7 ||
            failure.attempts != 1 || failure.terminal_reason != HttpTerminalReason::Permanent ||
            source.scheduler_stats().issued != 2)
            return false;
    }
    return true;
}

bool exhausted_and_priority() {
    for (const auto limit : {4U, 3U}) {
        auto fake = service(4);
        fake->outcomes[0] = {FakeRangeOutcome::Http500, FakeRangeOutcome::Http500,
                             FakeRangeOutcome::Http500};
        auto settings = config();
        settings.retry.consecutive_failure_limit = limit;
        HttpDataSource source(settings, miniav::test::fake_range_factory(fake));
        if (source.open("http://example.test/video").status != DataSourceOperationStatus::Error)
            return false;
        const auto failure = source.last_failure();
        const auto stats = source.scheduler_stats();
        const auto expected = limit == 3 ? HttpTerminalReason::ConsecutiveLimit
                                         : HttpTerminalReason::RetryExhausted;
        if (failure.error != HttpRangeError::UnexpectedHttpStatus ||
            failure.http_status != 500 || failure.attempts != 3 ||
            failure.terminal_reason != expected || stats.issued != 3 ||
            stats.retry_attempts != 2 || stats.retryable_failures != 3 ||
            stats.failed != 1 || stats.slots_in_use != 0)
            return false;
        std::vector<miniav::test::FakeRangeAttempt> attempts;
        {
            std::lock_guard<std::mutex> lock(fake->mutex);
            attempts = fake->attempts;
        }
        const auto first_delay = std::chrono::duration_cast<std::chrono::milliseconds>(
            attempts[1].started - attempts[0].started).count();
        const auto second_delay = std::chrono::duration_cast<std::chrono::milliseconds>(
            attempts[2].started - attempts[1].started).count();
        std::cout << "[ EXHAUST ] limit=" << limit << " delays_ms="
                  << first_delay << ',' << second_delay << " reason="
                  << static_cast<int>(failure.terminal_reason) << '\n';
        if (first_delay < 80 || second_delay < 170)
            return false;
    }
    return true;
}

bool success_resets_consecutive() {
    auto fake = service(12);
    fake->outcomes[1] = {FakeRangeOutcome::Timeout, FakeRangeOutcome::Success};
    fake->outcomes[2] = {FakeRangeOutcome::Timeout, FakeRangeOutcome::Success};
    HttpDataSource source(config(), miniav::test::fake_range_factory(fake));
    if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success)
        return false;
    std::vector<std::uint8_t> received;
    if (!read_all(source, received) || received != fake->bytes)
        return false;
    const auto stats = source.scheduler_stats();
    return stats.issued == 5 && stats.retryable_failures == 2 &&
           stats.consecutive_failures_peak == 1 && stats.consecutive_failures_current == 0;
}

bool cancel_open_and_worker_backoff() {
    for (const bool first_chunk : {true, false}) {
        auto fake = service(8);
        fake->outcomes[first_chunk ? 0 : 1] = {FakeRangeOutcome::Timeout};
        auto settings = config();
        settings.retry.initial_backoff = std::chrono::milliseconds(2000);
        settings.retry.max_backoff = std::chrono::milliseconds(2000);
        HttpDataSource source(settings, miniav::test::fake_range_factory(fake));
        DataSourceOperationStatus opened = DataSourceOperationStatus::Error;
        std::thread opening;
        if (first_chunk) {
            opening = std::thread([&] {
                opened = source.open("http://example.test/video").status;
            });
        } else if (source.open("http://example.test/video").status !=
                   DataSourceOperationStatus::Success) {
            return false;
        }
        const bool waiting = wait_until([&] { return source.scheduler_stats().retry_waiters == 1; });
        const auto start = std::chrono::steady_clock::now();
        source.cancel();
        if (opening.joinable()) opening.join();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        const auto stats = source.scheduler_stats();
        std::cout << "[ CANCEL BACKOFF ] first=" << first_chunk
                  << " wait_seen=" << waiting << " cleanup_ms=" << elapsed
                  << " issued=" << stats.issued << '\n';
        if (!waiting || elapsed > 500 || stats.retry_waiters != 0 ||
            stats.slots_in_use != 0 || stats.retry_attempts != 0 ||
            stats.failed != 0 || stats.permanent_failures != 0 ||
            source.last_failure().terminal_reason != HttpTerminalReason::None ||
            (first_chunk && opened != DataSourceOperationStatus::Cancelled))
            return false;
        source.cancel();
    }
    return true;
}

bool concurrent_limit_and_no_gap_skip() {
    auto fake = service(12);
    fake->outcomes[1] = {FakeRangeOutcome::Timeout, FakeRangeOutcome::Timeout};
    fake->outcomes[2] = {FakeRangeOutcome::Timeout, FakeRangeOutcome::Timeout};
    fake->blocked_attempts = {{1, 1}, {2, 1}, {1, 2}, {2, 2}};
    auto settings = config(2);
    HttpDataSource source(settings, miniav::test::fake_range_factory(fake));
    if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success ||
        !fake->wait_requests(3)) {
        source.cancel();
        return false;
    }
    fake->release_attempt(1, 1);
    if (!wait_until([&] { return source.scheduler_stats().retryable_failures == 1; })) {
        source.cancel(); return false;
    }
    fake->release_attempt(2, 1);
    if (!wait_until([&] { return source.scheduler_stats().retryable_failures == 2; }) ||
        !fake->wait_requests(5)) {
        source.cancel(); return false;
    }
    const auto before = source.ring_stats();
    fake->release_attempt(1, 2);
    if (!wait_until([&] { return source.scheduler_stats().retryable_failures == 3; })) {
        source.cancel(); return false;
    }
    fake->release_attempt(2, 2);
    std::uint8_t bytes[4]{};
    const auto prefix = source.read(bytes, 4);
    const auto terminal = source.read(bytes, 4);
    const auto failure = source.last_failure();
    const auto stats = source.scheduler_stats();
    std::cout << "[ CONSECUTIVE ] peak=" << stats.consecutive_failures_peak
              << " issued=" << stats.issued << " committed=" << stats.committed
              << " ring_end_before=" << before.end
              << " terminal_chunk=" << failure.number << '\n';
    return before.end == 4 && prefix.status == DataSourceReadStatus::Data &&
           prefix.bytes_read == 4 && terminal.status == DataSourceReadStatus::Error &&
           failure.terminal_reason == HttpTerminalReason::ConsecutiveLimit &&
           failure.attempts == 2 && stats.retryable_failures == 4 &&
           stats.consecutive_failures_peak == 4 && stats.issued == 5 &&
           stats.committed == 1 && stats.slots_peak <= 2 &&
           stats.reserved_body_peak <= 8 && stats.active_gets_peak <= 2 &&
           stats.slots_in_use == 0;
}

bool other_worker_success_resets_count() {
    auto fake = service(12);
    fake->outcomes[1] = {FakeRangeOutcome::Timeout, FakeRangeOutcome::Timeout,
                         FakeRangeOutcome::Success};
    fake->blocked_attempts = {{1, 2}, {2, 1}};
    HttpDataSource source(config(2), miniav::test::fake_range_factory(fake));
    if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success ||
        !fake->wait_requests(3) ||
        !wait_until([&] { return source.scheduler_stats().retryable_failures == 1; })) {
        source.cancel(); return false;
    }
    fake->release_attempt(2, 1);
    if (!wait_until([&] {
            const auto stats = source.scheduler_stats();
            return stats.completed == 2 && stats.consecutive_failures_current == 0;
        }) || !fake->wait_requests(4)) {
        source.cancel(); return false;
    }
    const auto waiting = source.scheduler_stats();
    if (source.ring_stats().end != 4 || waiting.slots_in_use != 2 ||
        waiting.reserved_body_bytes != 8 || waiting.ready_body_bytes != 4) {
        source.cancel(); return false;
    }
    fake->release_attempt(1, 2);
    std::vector<std::uint8_t> received;
    if (!read_all(source, received) || received != fake->bytes)
        return false;
    const auto stats = source.scheduler_stats();
    std::cout << "[ CROSS WORKER RESET ] failures=" << stats.retryable_failures
              << " consecutive_peak=" << stats.consecutive_failures_peak
              << " issued=" << stats.issued << '\n';
    return stats.retryable_failures == 2 &&
           stats.consecutive_failures_peak == 1 &&
           stats.consecutive_failures_current == 0 &&
           stats.issued == 5 && stats.committed == 3 &&
           stats.slots_peak <= 2 && stats.reserved_body_peak <= 8;
}

bool invalid_locator_is_permanent() {
    auto fake = service(4);
    HttpDataSource source(config(), miniav::test::fake_range_factory(fake));
    const auto result = source.open("");
    const auto failure = source.last_failure();
    const auto stats = source.scheduler_stats();
    std::cout << "[ INVALID LOCATOR ] reason=" << static_cast<int>(failure.terminal_reason)
              << " attempts=" << failure.attempts << " issued=" << stats.issued << '\n';
    return result.status == DataSourceOperationStatus::Error &&
           result.error == std::errc::invalid_argument &&
           failure.error == HttpRangeError::InvalidUrl &&
           failure.terminal_reason == HttpTerminalReason::Permanent &&
           failure.attempts == 0 && stats.issued == 0 && stats.failed == 1;
}

bool oversized_first_response_is_permanent() {
    auto fake = service(8);
    fake->reported_totals[0] =
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1;
    HttpDataSource source(config(), miniav::test::fake_range_factory(fake));
    const auto opened = source.open("http://example.test/video");
    const auto failure = source.last_failure();
    const auto stats = source.scheduler_stats();
    std::cout << "[ OVERSIZED RESOURCE ] reason="
              << static_cast<int>(failure.terminal_reason)
              << " permanent=" << stats.permanent_failures
              << " attempts=" << failure.attempts << '\n';
    return opened.status == DataSourceOperationStatus::Error &&
           failure.error == HttpRangeError::ContentRangeMismatch &&
           failure.terminal_reason == HttpTerminalReason::Permanent &&
           failure.http_status == 206 && failure.attempts == 1 &&
           stats.issued == 1 && stats.permanent_failures == 1 &&
           stats.retry_attempts == 0 && source.ring_stats().resident_bytes == 0;
}

bool changed_resource_and_cancel_diagnostics() {
    auto fake = service(12);
    fake->reported_totals[1] = 16;
    HttpDataSource source(config(), miniav::test::fake_range_factory(fake));
    if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success)
        return false;
    std::uint8_t bytes[4]{};
    const auto prefix = source.read(bytes, 4);
    const auto terminal = source.read(bytes, 4);
    const auto before = source.last_failure();
    source.cancel();
    source.cancel();
    const auto after = source.last_failure();
    const auto stats = source.scheduler_stats();
    return prefix.status == DataSourceReadStatus::Data && prefix.bytes_read == 4 &&
           terminal.status == DataSourceReadStatus::Error &&
           before.error == HttpRangeError::ContentRangeMismatch &&
           before.terminal_reason == HttpTerminalReason::Permanent &&
           before.number == 1 && before.first == 4 && before.last == 7 &&
           before.attempts == 1 && before.http_status == 206 &&
           after.error == before.error && after.http_status == before.http_status &&
           after.system_error == before.system_error && after.number == before.number &&
           after.first == before.first && after.last == before.last &&
           after.attempts == before.attempts && after.terminal_reason == before.terminal_reason &&
           stats.issued == 2 && stats.failed == 1 && stats.permanent_failures == 1 &&
           stats.retryable_failures == 0 &&
           source.read(bytes, 4).status == DataSourceReadStatus::Cancelled;
}

bool terminal_wakes_other_backoff() {
    auto fake = service(12);
    fake->outcomes[1] = {FakeRangeOutcome::Timeout};
    fake->outcomes[2] = {FakeRangeOutcome::Forbidden};
    fake->blocked_attempts = {{2, 1}};
    auto settings = config(2);
    settings.retry.initial_backoff = std::chrono::milliseconds(2000);
    settings.retry.max_backoff = std::chrono::milliseconds(2000);
    HttpDataSource source(settings, miniav::test::fake_range_factory(fake));
    if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success ||
        !fake->wait_requests(3) ||
        !wait_until([&] { return source.scheduler_stats().retry_waiters == 1; })) {
        source.cancel(); return false;
    }
    const auto start = std::chrono::steady_clock::now();
    fake->release_attempt(2, 1);
    std::uint8_t bytes[4]{};
    const auto prefix = source.read(bytes, 4);
    const auto terminal = source.read(bytes, 4);
    const auto elapsed = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();
    const auto failure = source.last_failure();
    const auto stats = source.scheduler_stats();
    std::cout << "[ TERMINAL WAKES BACKOFF ] cleanup_ms=" << elapsed
              << " issued=" << stats.issued << " waiters=" << stats.retry_waiters << '\n';
    return prefix.status == DataSourceReadStatus::Data && prefix.bytes_read == 4 &&
           terminal.status == DataSourceReadStatus::Error && elapsed < 500 &&
           failure.error == HttpRangeError::Forbidden && failure.number == 2 &&
           failure.terminal_reason == HttpTerminalReason::Permanent &&
           stats.failed == 1 && stats.retry_waiters == 0 && stats.active_gets == 0 &&
           stats.slots_in_use == 0 && stats.issued == 3 && stats.retry_attempts == 0 &&
           stats.retryable_failures == 1 && stats.permanent_failures == 1;
}

bool disabled_retries_and_backoff_cap() {
    {
        auto fake = service(4);
        fake->outcomes[0] = {FakeRangeOutcome::Timeout};
        auto settings = config();
        settings.retry.max_retries = 0;
        HttpDataSource source(settings, miniav::test::fake_range_factory(fake));
        if (source.open("http://example.test/video").status != DataSourceOperationStatus::Error ||
            source.last_failure().terminal_reason != HttpTerminalReason::RetryExhausted ||
            source.last_failure().attempts != 1 || source.scheduler_stats().issued != 1 ||
            source.scheduler_stats().retry_attempts != 0)
            return false;
    }
    auto fake = service(4);
    fake->outcomes[0] = {FakeRangeOutcome::Timeout, FakeRangeOutcome::Timeout,
                         FakeRangeOutcome::Timeout, FakeRangeOutcome::Timeout};
    auto settings = config();
    settings.retry.max_retries = 4;
    settings.retry.consecutive_failure_limit = 64;
    settings.retry.initial_backoff = std::chrono::milliseconds(10);
    settings.retry.max_backoff = std::chrono::milliseconds(15);
    HttpDataSource source(settings, miniav::test::fake_range_factory(fake));
    if (source.open("http://example.test/video").status != DataSourceOperationStatus::Success)
        return false;
    std::lock_guard<std::mutex> lock(fake->mutex);
    if (fake->attempts.size() != 5)
        return false;
    std::cout << "[ BACKOFF CAP ] configured_ms=10,15,15,15 actual_ms=";
    for (std::size_t i = 1; i < fake->attempts.size(); ++i) {
        const auto delay = std::chrono::duration<double, std::milli>(
            fake->attempts[i].started - fake->attempts[i - 1].started).count();
        std::cout << delay << (i == 4 ? '\n' : ',');
        if (delay < (i == 1 ? 10 : 15) || delay > 500)
            return false;
    }
    return source.scheduler_stats().retry_attempts == 4;
}

bool permanent_precedes_limits() {
    auto fake = service(4);
    fake->outcomes[0] = {FakeRangeOutcome::Timeout, FakeRangeOutcome::Timeout,
                         FakeRangeOutcome::Forbidden};
    auto settings = config();
    settings.retry.consecutive_failure_limit = 3;
    HttpDataSource source(settings, miniav::test::fake_range_factory(fake));
    if (source.open("http://example.test/video").status != DataSourceOperationStatus::Error)
        return false;
    const auto failure = source.last_failure();
    const auto stats = source.scheduler_stats();
    return failure.error == HttpRangeError::Forbidden && failure.http_status == 403 &&
           failure.attempts == 3 && failure.terminal_reason == HttpTerminalReason::Permanent &&
           stats.retryable_failures == 2 && stats.permanent_failures == 1 &&
           stats.consecutive_failures_current == 2 && stats.issued == 3 &&
           stats.failed == 1;
}
}

int main() {
    const miniav::test::TestCase tests[] = {
        {"recovery_same_ranges_and_budget", recovery_same_ranges_and_budget},
        {"permanent_and_prefix", permanent_and_prefix},
        {"exhausted_and_priority", exhausted_and_priority},
        {"success_resets_consecutive", success_resets_consecutive},
        {"cancel_open_and_worker_backoff", cancel_open_and_worker_backoff},
        {"concurrent_limit_and_no_gap_skip", concurrent_limit_and_no_gap_skip},
        {"other_worker_success_resets_count", other_worker_success_resets_count},
        {"invalid_locator_is_permanent", invalid_locator_is_permanent},
        {"oversized_first_response_is_permanent", oversized_first_response_is_permanent},
        {"changed_resource_and_cancel_diagnostics", changed_resource_and_cancel_diagnostics},
        {"terminal_wakes_other_backoff", terminal_wakes_other_backoff},
        {"disabled_retries_and_backoff_cap", disabled_retries_and_backoff_cap},
        {"permanent_precedes_limits", permanent_precedes_limits}};
    return miniav::test::run_test_cases("http_retry", tests);
}
