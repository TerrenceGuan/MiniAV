#pragma once

#include "Media/DataSource/HttpChunkScheduler.h"
#include "Media/DataSource/IDataSource.h"

#include <atomic>
#include <chrono>

// 顺序读取的 HTTP 数据源；普通调用由调用方串行，取消可并发。
class HttpDataSource final : public IDataSource {
  public:
    explicit HttpDataSource(HttpDataSourceConfig config = {},
                            HttpBackendFactory backend_factory = {});
    ~HttpDataSource() override;
    HttpDataSource(const HttpDataSource&) = delete;
    HttpDataSource& operator=(const HttpDataSource&) = delete;

    DataSourceOperationResult open(const std::string& locator) override;
    DataSourceReadResult read(std::uint8_t* destination, std::size_t capacity) override;
    DataSourceOperationResult seek(std::int64_t offset, SeekOrigin origin) override;
    DataSourceSizeResult size() override;
    void cancel() noexcept override;

    HttpChunkStats scheduler_stats() const noexcept;
    ByteRingBufferStats ring_stats() const noexcept;
    HttpChunkFailure last_failure() const noexcept;
    bool fully_resident(std::uint64_t number) const;

  private:
    ByteRingBuffer ring_;
    HttpChunkScheduler scheduler_;
    std::atomic<bool> open_attempted_{false};
    std::uint64_t logical_position_ = 0;
    std::uint64_t active_generation_ = 1;
    std::uint64_t pending_skip_target_ = 0;
    bool pending_skip_ = false;
    bool telemetry_enabled_ = false;
    std::uint64_t last_avoided_logged_ = 0;
    std::chrono::steady_clock::time_point telemetry_started_at_{};
    std::chrono::steady_clock::time_point next_telemetry_{};
};
