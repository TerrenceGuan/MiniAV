#pragma once

#include "Media/DataSource/IDataSource.h"

#include <atomic>
#include <fstream>
#include <mutex>
#include <string>

// 本地文件数据源。
class FileDataSource final : public IDataSource
{
public:
    FileDataSource() = default;
    ~FileDataSource() override;

    FileDataSource(const FileDataSource&) = delete;
    FileDataSource& operator=(const FileDataSource&) = delete;
    FileDataSource(FileDataSource&&) = delete;
    FileDataSource& operator=(FileDataSource&&) = delete;

    // 打开文件。
    DataSourceOperationResult open(const std::string& locator) override;
    // 分块读取文件。
    DataSourceReadResult read(
        std::uint8_t* destination,
        std::size_t capacity) override;
    // 调整文件位置。
    DataSourceOperationResult seek(
        std::int64_t offset,
        SeekOrigin origin) override;
    // 查询文件大小。
    DataSourceSizeResult size() override;
    // 终止并关闭文件。
    void cancel() noexcept override;

private:
    // 在持锁状态下关闭文件。
    void close_locked() noexcept;

    mutable std::mutex mutex_; // 文件操作锁。
    std::ifstream file_; // 文件流。
    std::atomic<bool> cancelled_{false}; // 取消标志。
    bool opened_ = false; // 打开状态。
    std::uint64_t size_bytes_ = 0; // 文件总字节数。
    std::uint64_t position_bytes_ = 0; // 当前读位置。
};
