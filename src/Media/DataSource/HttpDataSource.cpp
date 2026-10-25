#include "Media/DataSource/HttpDataSource.h"

#include <utility>

namespace {
ByteRingBufferConfig checked_ring_config(const HttpDataSourceConfig& config) {
    config.validate();
    return config.ring;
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
    if (scheduler_.open(locator))
        return {DataSourceOperationStatus::Success, {}};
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
    const auto result = ring_.read(1, destination, capacity);
    if (result.status == ByteRingStatus::Data) {
        scheduler_.note_read();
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

DataSourceOperationResult HttpDataSource::seek(std::int64_t, SeekOrigin) {
    if (scheduler_.cancelled())
        return {DataSourceOperationStatus::Cancelled, {}};
    if (!scheduler_.opened())
        return {DataSourceOperationStatus::Error,
                std::make_error_code(std::errc::bad_file_descriptor)};
    return {DataSourceOperationStatus::Error,
            std::make_error_code(std::errc::operation_not_supported)};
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
