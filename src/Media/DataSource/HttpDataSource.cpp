#include "Media/DataSource/HttpDataSource.h"
#include "Common/Logger.h"

#include <cstdlib>
#include <limits>
#include <utility>

namespace {
ByteRingBufferConfig checked_ring_config(const HttpDataSourceConfig& config) {
    config.validate();
    return config.ring;
}
bool calculate_target(std::uint64_t base, std::int64_t offset, std::uint64_t& target) {
    if (offset < 0) {
        const auto magnitude = static_cast<std::uint64_t>(-(offset + 1)) + 1;
        if (magnitude > base)
            return false;
        target = base - magnitude;
        return true;
    }
    const auto positive = static_cast<std::uint64_t>(offset);
    if (positive > std::numeric_limits<std::uint64_t>::max() - base)
        return false;
    target = base + positive;
    return true;
}
} // 匿名命名空间

HttpDataSource::HttpDataSource(HttpDataSourceConfig config, HttpBackendFactory backend_factory)
    : ring_(checked_ring_config(config)), scheduler_(ring_, config, std::move(backend_factory)) {}

HttpDataSource::~HttpDataSource() { cancel(); }

DataSourceOperationResult HttpDataSource::open(const std::string& locator) {
    if (scheduler_.cancelled())
        return {DataSourceOperationStatus::Cancelled, {}};
    if (open_attempted_.exchange(true))
        return {DataSourceOperationStatus::Error,
                std::make_error_code(std::errc::operation_not_permitted)};
    if (scheduler_.open(locator)) {
        telemetry_enabled_ = std::getenv("MINIAV_HTTP_TELEMETRY") != nullptr;
        telemetry_started_at_ = std::chrono::steady_clock::now();
        next_telemetry_ = telemetry_started_at_;
        logical_position_ = 0;
        active_generation_ = ring_.stats().generation;
        pending_skip_ = false;
        return {DataSourceOperationStatus::Success, {}};
    }
    if (scheduler_.cancelled())
        return {DataSourceOperationStatus::Cancelled, {}};
    return {DataSourceOperationStatus::Error, scheduler_.error_code()};
}

DataSourceReadResult HttpDataSource::read(std::uint8_t* destination, std::size_t capacity) {
    if (scheduler_.cancelled())
        return {DataSourceReadStatus::Cancelled, 0, {}};
    if (!scheduler_.opened())
        return {DataSourceReadStatus::Error, 0,
                std::make_error_code(std::errc::bad_file_descriptor)};
    if (capacity == 0)
        return {DataSourceReadStatus::Data, 0, {}};
    if (!destination)
        return {DataSourceReadStatus::Error, 0,
                std::make_error_code(std::errc::invalid_argument)};
    if (pending_skip_) {
        const auto skipped = ring_.skip_to(active_generation_, pending_skip_target_);
        if (skipped == ByteRingStatus::Cancelled || scheduler_.cancelled())
            return {DataSourceReadStatus::Cancelled, 0, {}};
        if (skipped != ByteRingStatus::Ok) {
            scheduler_.join_after_failure();
            return {DataSourceReadStatus::Error, 0, scheduler_.error_code() ?
                scheduler_.error_code() : std::make_error_code(std::errc::io_error)};
        }
        pending_skip_ = false;
    }
    const auto result = ring_.read(active_generation_, destination, capacity);
    if (result.status == ByteRingStatus::Data) {
        scheduler_.note_consumed(logical_position_, result.bytes_read);
        logical_position_ += result.bytes_read;
        if (telemetry_enabled_) {
            const auto stats = scheduler_.stats();
            if (stats.avoided_download_bytes > last_avoided_logged_) {
                last_avoided_logged_ = stats.avoided_download_bytes;
                LOG_INFO("HTTP cache telemetry: hits=" +
                         std::to_string(stats.cache_hit_seeks) +
                         " avoided_requests=" + std::to_string(stats.avoided_requests) +
                         " avoided_bytes=" + std::to_string(last_avoided_logged_));
            }
        }
        if (telemetry_enabled_ && std::chrono::steady_clock::now() >= next_telemetry_) {
            const auto ring = ring_.stats();
            const auto chunks = scheduler_.stats();
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - telemetry_started_at_).count();
            LOG_INFO("HTTP telemetry: elapsed_ms=" + std::to_string(elapsed_ms) +
                     " resident=" + std::to_string(ring.resident_bytes) +
                     " unread=" + std::to_string(ring.unread_bytes) +
                     " reserved=" + std::to_string(chunks.reserved_body_bytes) +
                     " requests=" + std::to_string(chunks.issued) +
                     " retries=" + std::to_string(chunks.retry_attempts));
            next_telemetry_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        }
        return {DataSourceReadStatus::Data, result.bytes_read, {}};
    }
    if (result.status == ByteRingStatus::Eof)
        return {DataSourceReadStatus::Eof, 0, {}};
    if (result.status == ByteRingStatus::Cancelled)
        return {DataSourceReadStatus::Cancelled, 0, {}};
    if (result.status == ByteRingStatus::Error) {
        scheduler_.join_after_failure();
        return {DataSourceReadStatus::Error, 0, result.error};
    }
    return {DataSourceReadStatus::Error, 0,
            std::make_error_code(std::errc::state_not_recoverable)};
}

DataSourceOperationResult HttpDataSource::seek(std::int64_t offset, SeekOrigin origin) {
    if (scheduler_.cancelled())
        return {DataSourceOperationStatus::Cancelled, {}};
    if (!scheduler_.opened())
        return {DataSourceOperationStatus::Error,
                std::make_error_code(std::errc::bad_file_descriptor)};
    if (scheduler_.last_failure().terminal_reason != HttpTerminalReason::None)
        return {DataSourceOperationStatus::Error, scheduler_.error_code()};
    const auto total = scheduler_.total_size();
    std::uint64_t base = 0;
    switch (origin) {
    case SeekOrigin::Begin:
        break;
    case SeekOrigin::Current:
        base = logical_position_;
        break;
    case SeekOrigin::End:
        base = total;
        break;
    default:
        return {DataSourceOperationStatus::Error,
                std::make_error_code(std::errc::invalid_argument)};
    }
    std::uint64_t target = 0;
    if (!calculate_target(base, offset, target) || target > total)
        return {DataSourceOperationStatus::Error,
                std::make_error_code(std::errc::result_out_of_range)};
    if (target == logical_position_)
        return scheduler_.cancelled() ?
            DataSourceOperationResult{DataSourceOperationStatus::Cancelled, {}} :
            DataSourceOperationResult{DataSourceOperationStatus::Success, {}};
    const auto result = scheduler_.seek_to(target);
    if (result.status == HttpSeekStatus::Cancelled)
        return {DataSourceOperationStatus::Cancelled, {}};
    if (result.status == HttpSeekStatus::Error)
        return {DataSourceOperationStatus::Error, result.error};
    logical_position_ = target;
    active_generation_ = result.generation;
    const auto snapshot = ring_.stats();
    pending_skip_ = snapshot.read < target;
    pending_skip_target_ = target;
    if (telemetry_enabled_) {
        const auto stats = scheduler_.stats();
        LOG_INFO("HTTP seek telemetry: target=" + std::to_string(target) +
                 " hit=" + std::to_string(result.cache_hit) +
                 " hits=" + std::to_string(stats.cache_hit_seeks) +
                 " requests=" + std::to_string(stats.issued) +
                 " avoided_bytes=" + std::to_string(stats.avoided_download_bytes));
    }
    return {DataSourceOperationStatus::Success, {}};
}

DataSourceSizeResult HttpDataSource::size() {
    if (scheduler_.cancelled())
        return {DataSourceSizeStatus::Cancelled, 0, {}};
    if (!scheduler_.opened())
        return {DataSourceSizeStatus::Error, 0,
                std::make_error_code(std::errc::bad_file_descriptor)};
    return {DataSourceSizeStatus::Known, scheduler_.total_size(), {}};
}

void HttpDataSource::cancel() noexcept { scheduler_.cancel(); }
HttpChunkStats HttpDataSource::scheduler_stats() const noexcept { return scheduler_.stats(); }
ByteRingBufferStats HttpDataSource::ring_stats() const noexcept { return ring_.stats(); }
HttpChunkFailure HttpDataSource::last_failure() const noexcept { return scheduler_.last_failure(); }
bool HttpDataSource::fully_resident(std::uint64_t number) const {
    return scheduler_.fully_resident(number);
}
