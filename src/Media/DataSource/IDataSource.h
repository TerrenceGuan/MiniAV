#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <system_error>

// 定位基准。
enum class SeekOrigin
{
    Begin,
    Current,
    End
};

// 操作状态。
enum class DataSourceOperationStatus
{
    Success,
    Cancelled,
    Error
};

// 打开和定位的结果。
struct DataSourceOperationResult
{
    DataSourceOperationStatus status = DataSourceOperationStatus::Error; // 结果状态。
    std::error_code error; // 错误详情。
};

// 读取状态。
enum class DataSourceReadStatus
{
    Data,
    Eof,
    Cancelled,
    Error
};

// 单次读取结果。
struct DataSourceReadResult
{
    DataSourceReadStatus status = DataSourceReadStatus::Error; // 结果状态。
    std::size_t bytes_read = 0; // 有效字节数。
    std::error_code error; // 错误详情。
};

// 大小查询状态。
enum class DataSourceSizeStatus
{
    Known,
    Unknown,
    Cancelled,
    Error
};

// 资源大小结果。
struct DataSourceSizeResult
{
    DataSourceSizeStatus status = DataSourceSizeStatus::Error; // 结果状态。
    std::uint64_t bytes = 0; // 资源字节数。
    std::error_code error; // 错误详情。
};

// 统一字节数据源。
class IDataSource
{
public:
    virtual ~IDataSource() = default;

    // 打开、读取、定位和查询由调用方串行执行；取消可并发调用。
    // 打开资源。
    virtual DataSourceOperationResult open(const std::string& locator) = 0;
    // 读取字节。
    virtual DataSourceReadResult read(
        std::uint8_t* destination,
        std::size_t capacity) = 0;
    // 调整读位置。
    virtual DataSourceOperationResult seek(
        std::int64_t offset,
        SeekOrigin origin) = 0;
    // 查询资源大小。
    virtual DataSourceSizeResult size() = 0;

    // 终止操作并释放资源；重复调用安全。
    virtual void cancel() noexcept = 0;
};
