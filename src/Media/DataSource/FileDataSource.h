#pragma once

#include "Media/DataSource/IDataSource.h"

#include <atomic>
#include <fstream>
#include <mutex>
#include <string>

class FileDataSource final : public IDataSource
{
public:
    FileDataSource() = default;
    ~FileDataSource() override;

    FileDataSource(const FileDataSource&) = delete;
    FileDataSource& operator=(const FileDataSource&) = delete;
    FileDataSource(FileDataSource&&) = delete;
    FileDataSource& operator=(FileDataSource&&) = delete;

    DataSourceOperationResult open(const std::string& locator) override;
    DataSourceReadResult read(
        std::uint8_t* destination,
        std::size_t capacity) override;
    DataSourceOperationResult seek(
        std::int64_t offset,
        SeekOrigin origin) override;
    DataSourceSizeResult size() override;
    void cancel() noexcept override;

private:
    void close_locked() noexcept;

    mutable std::mutex mutex_;
    std::ifstream file_;
    std::atomic<bool> cancelled_{false};
    bool opened_ = false;
    std::uint64_t size_bytes_ = 0;
    std::uint64_t position_bytes_ = 0;
};
