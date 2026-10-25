#include "Media/DataSource/HttpChunkScheduler.h"
#include "Tests/Support/FakeRangeService.h"
#include "Tests/Support/TestRunner.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <thread>
#include <windows.h>
#include <winhttp.h>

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

void timed_cancel(HttpChunkScheduler& scheduler, const char* scenario) {
    const auto start = std::chrono::steady_clock::now();
    scheduler.cancel();
    const auto elapsed = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();
    std::cout << "[ CANCEL ] scenario=" << scenario << " cleanup_ms=" << elapsed << '\n';
}

bool worker_counts_and_budget() {
    for (std::size_t workers : {1U, 2U, 4U}) {
        auto fake = service();
        for (std::uint64_t i = 1; i <= 4; ++i)
            fake->blocked.insert(i);
        ByteRingBuffer ring(config(workers).ring);
        HttpChunkScheduler scheduler(ring, config(workers),
                                     miniav::test::fake_range_factory(fake));
        if (scheduler.error_code() || !scheduler.open("http://example.test/video") ||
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
        waiting.ready_body_bytes != 4 || waiting.ready_body_peak < 4 || before.end != 4) {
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
        timed_cancel(scheduler, "credit");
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
        const auto committing = scheduler.stats().committing_body_bytes;
        timed_cancel(scheduler, "commit_space");
        if (!first_committed || !waiting || committing != 4 ||
            scheduler.stats().slots_in_use != 0 || scheduler.stats().committing_body_bytes != 0)
            return false;
    }
    {
        auto fake = service();
        auto value = config(1);
        value.ring = {16, 12, 4};
        ByteRingBuffer ring(value.ring);
        HttpChunkScheduler scheduler(ring, value, miniav::test::fake_range_factory(fake));
        if (!scheduler.open("http://example.test/video"))
            return false;
        const bool waiting = wait_until([&] { return ring.stats().producer_waiters == 1; });
        timed_cancel(scheduler, "production_permit");
        if (!waiting || scheduler.stats().slots_in_use != 0)
            return false;
    }
    return true;
}

bool rejects_worker_count_before_allocation() {
    auto bad = config(2);
    bad.download_workers = std::numeric_limits<std::size_t>::max();
    ByteRingBuffer ring(config(2).ring);
    try {
        HttpChunkScheduler scheduler(ring, bad);
    } catch (const std::invalid_argument&) {
        return true;
    } catch (const std::exception& error) {
        std::cerr << "task slots allocated before validation: " << error.what() << '\n';
    }
    return false;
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

bool retry_classification_and_config() {
    using C = HttpFailureClass;
    const std::error_code none;
    const std::error_code reset(ERROR_WINHTTP_CONNECTION_ERROR, std::system_category());
    const std::error_code unknown(12345, std::system_category());
    if (classify_http_failure(HttpRangeError::None, 206, none) != C::Success ||
        classify_http_failure(HttpRangeError::Cancelled, 0, none) != C::Cancelled ||
        classify_http_failure(HttpRangeError::ConnectTimeout, 0, none) != C::Retryable ||
        classify_http_failure(HttpRangeError::ReadTimeout, 0, none) != C::Retryable ||
        classify_http_failure(HttpRangeError::ShortBody, 206, none) != C::Retryable ||
        classify_http_failure(HttpRangeError::UnexpectedHttpStatus, 500, none) != C::Retryable ||
        classify_http_failure(HttpRangeError::UnexpectedHttpStatus, 599, none) != C::Retryable ||
        classify_http_failure(HttpRangeError::UnexpectedHttpStatus, 499, none) != C::Permanent ||
        classify_http_failure(HttpRangeError::UnexpectedHttpStatus, 600, none) != C::Permanent ||
        classify_http_failure(HttpRangeError::UnexpectedHttpStatus, 429, none) != C::Permanent ||
        classify_http_failure(HttpRangeError::TransportError, 0, reset) != C::Retryable ||
        classify_http_failure(HttpRangeError::TransportError, 0, unknown) != C::Permanent ||
        classify_http_failure(HttpRangeError::TransportError, 0,
            {ERROR_WINHTTP_CONNECTION_ERROR, std::generic_category()}) != C::Permanent)
        return false;
    for (const auto error : {HttpRangeError::InvalidRequest, HttpRangeError::InvalidUrl,
             HttpRangeError::UnsupportedScheme, HttpRangeError::ConcurrentRequestNotAllowed,
             HttpRangeError::Forbidden, HttpRangeError::NotFound,
             HttpRangeError::RangeNotSatisfiable, HttpRangeError::RangeNotSupported,
             HttpRangeError::MalformedResponse, HttpRangeError::HeaderTooLarge,
             HttpRangeError::MissingRequiredHeader, HttpRangeError::UnsupportedTransferEncoding,
             HttpRangeError::UnsupportedContentEncoding,
             HttpRangeError::ConflictingHeader, HttpRangeError::ContentRangeMismatch,
             HttpRangeError::ContentLengthMismatch, HttpRangeError::ResponseBodyTooLarge,
             HttpRangeError::RedirectError, HttpRangeError::RedirectLimitExceeded,
             HttpRangeError::RedirectLoop}) {
        if (classify_http_failure(error, 0, none) != C::Permanent)
            return false;
    }
    auto value = config(2);
    value.validate();
    const auto rejected = [&](HttpDataSourceConfig bad) {
        try { bad.validate(); } catch (const std::invalid_argument&) { return true; }
        return false;
    };
    value.retry.max_retries = 17;
    if (!rejected(value)) return false;
    value = config(2);
    value.retry.initial_backoff = std::chrono::milliseconds(0);
    if (!rejected(value)) return false;
    value = config(2);
    value.retry.max_backoff = std::chrono::milliseconds(10);
    if (!rejected(value)) return false;
    value = config(2);
    value.retry.consecutive_failure_limit = 0;
    if (!rejected(value)) return false;
    value = config(2);
    value.retry.consecutive_failure_limit = 65;
    if (!rejected(value)) return false;
    value = config(2);
    value.retry.max_backoff = std::chrono::milliseconds(60001);
    if (!rejected(value)) return false;
    value = config(2);
    value.retry.max_retries = 0;
    value.retry.consecutive_failure_limit = 1;
    value.validate();
    value.retry.max_retries = 16;
    value.retry.consecutive_failure_limit = 64;
    value.retry.initial_backoff = std::chrono::milliseconds(60000);
    value.retry.max_backoff = value.retry.initial_backoff;
    value.validate();
    return true;
}
}

int main() {
    const miniav::test::TestCase tests[] = {
        {"worker_counts_and_budget", worker_counts_and_budget},
        {"later_ready_does_not_jump_head", later_ready_does_not_jump_head},
        {"cancel_during_first_request", cancel_during_first_request},
        {"cancel_credit_and_commit_waits", cancel_credit_and_commit_waits},
        {"rejects_worker_count_before_allocation", rejects_worker_count_before_allocation},
        {"concurrent_cancel_and_partial_start", concurrent_cancel_and_partial_start},
        {"retry_classification_and_config", retry_classification_and_config}};
    return miniav::test::run_test_cases("http_chunk_scheduler", tests);
}
