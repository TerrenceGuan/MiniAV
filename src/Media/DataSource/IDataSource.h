#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <system_error>

enum class SeekOrigin
{
    Begin,
    Current,
    End
};

enum class DataSourceOperationStatus
{
    Success,
    Cancelled,
    Error
};

struct DataSourceOperationResult
{
    DataSourceOperationStatus status = DataSourceOperationStatus::Error;
    std::error_code error;
};

enum class DataSourceReadStatus
{
    Data,
    Eof,
    Cancelled,
    Error
};

struct DataSourceReadResult
{
    DataSourceReadStatus status = DataSourceReadStatus::Error;
    std::size_t bytes_read = 0;
    std::error_code error;
};

enum class DataSourceSizeStatus
{
    Known,
    Unknown,
    Cancelled,
    Error
};

struct DataSourceSizeResult
{
    DataSourceSizeStatus status = DataSourceSizeStatus::Error;
    std::uint64_t bytes = 0;
    std::error_code error;
};

class IDataSource
{
public:
    virtual ~IDataSource() = default;

    // open/read/seek/size are serialized by the caller. cancel may be called
    // concurrently to request that an in-flight operation stop.
    virtual DataSourceOperationResult open(const std::string& locator) = 0;
    virtual DataSourceReadResult read(
        std::uint8_t* destination,
        std::size_t capacity) = 0;
    virtual DataSourceOperationResult seek(
        std::int64_t offset,
        SeekOrigin origin) = 0;
    virtual DataSourceSizeResult size() = 0;

    // Cancellation is idempotent and terminal. Implementations wake their own
    // interruptible waits and release owned workers/resources before returning.
    virtual void cancel() noexcept = 0;
};
