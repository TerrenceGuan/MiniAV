#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <system_error>
#include <vector>

// 固定容量与背压水位。
struct ByteRingBufferConfig {
    std::size_t capacity = 8U * 1024U * 1024U;
    std::size_t high_watermark = 6U * 1024U * 1024U;
    std::size_t low_watermark = 3U * 1024U * 1024U;
};

// 操作结果；Ok 表示控制操作成功，Data 表示读到字节。
enum class ByteRingStatus {
    Ok,
    Data,
    Eof,
    Cancelled,
    Stale,
    Finished,
    Error,
    InvalidArgument,
    InvalidOffset,
    TooLarge,
    OffsetOverflow
};

// 读取结果。
struct ByteRingReadResult {
    ByteRingStatus status = ByteRingStatus::Error;
    std::size_t bytes_read = 0;
    std::error_code error;
};

// 重置结果。
struct ByteRingResetResult {
    ByteRingStatus status = ByteRingStatus::Error;
    std::uint64_t generation = 0;
};

// 当前窗口及等待者统计。
struct ByteRingBufferStats {
    std::uint64_t generation = 0;
    std::uint64_t base = 0;
    std::uint64_t read = 0;
    std::uint64_t end = 0;
    std::size_t resident_bytes = 0;
    std::size_t unread_bytes = 0;
    std::size_t history_bytes = 0;
    std::size_t peak_resident_bytes = 0;
    std::size_t peak_unread_bytes = 0;
    std::size_t read_waiters = 0;
    std::size_t write_waiters = 0;
    std::size_t producer_waiters = 0;
    bool production_paused = false;
};

// 单一共享读游标的字节环形缓冲。
class ByteRingBuffer {
  public:
    explicit ByteRingBuffer(ByteRingBufferConfig config = {});

    ByteRingBuffer(const ByteRingBuffer&) = delete;
    ByteRingBuffer& operator=(const ByteRingBuffer&) = delete;
    ByteRingBuffer(ByteRingBuffer&&) = delete;
    ByteRingBuffer& operator=(ByteRingBuffer&&) = delete;

    // 等待背压解除；许可不预留空间，提交时仍检查容量。
    ByteRingStatus wait_for_production(std::uint64_t generation);
    // 在指定文件偏移提交完整连续块。
    ByteRingStatus commit(std::uint64_t generation, std::uint64_t offset, const std::uint8_t* data,
                          std::size_t size);
    // 消费共享读游标上的字节；空但未结束时等待。
    ByteRingReadResult read(std::uint64_t generation, std::uint8_t* destination,
                            std::size_t capacity);

    // 结束或报错当前代次。
    ByteRingStatus finish(std::uint64_t generation);
    ByteRingStatus fail(std::uint64_t generation, std::error_code error);
    // 清空窗口并开启新代次；已取消对象不能重置。
    ByteRingResetResult reset(std::uint64_t new_offset);
    // 整个必需片仍驻留时保留窗口、移动读游标并开启新代次。
    ByteRingResetResult reposition_if_resident(std::uint64_t first, std::uint64_t last,
                                               std::uint64_t target);
    // 文件末尾仍为窗口末尾时保留历史并开启新代次。
    ByteRingResetResult reposition_at_end(std::uint64_t offset);
    // 等目标字节进入连续窗口后跳过其前缀；失败和取消会真实唤醒。
    ByteRingStatus skip_to(std::uint64_t generation, std::uint64_t target);
    // 终止对象并唤醒所有等待者。
    void cancel() noexcept;
    ByteRingBufferStats stats() const noexcept;

  private:
    enum class State { Open, Finished, Failed, Cancelled };

    ByteRingStatus state_result_locked(std::uint64_t generation) const noexcept;
    bool has_room_locked(std::size_t size) const noexcept;
    void update_backpressure_locked() noexcept;
    void notify_all() noexcept;

    const ByteRingBufferConfig config_;
    std::vector<std::uint8_t> bytes_;
    mutable std::mutex mutex_;
    std::condition_variable readable_;
    std::condition_variable writable_;
    std::condition_variable production_allowed_;
    std::uint64_t generation_ = 1;
    std::uint64_t base_ = 0;
    std::uint64_t read_ = 0;
    std::uint64_t end_ = 0;
    std::size_t peak_resident_bytes_ = 0;
    std::size_t peak_unread_bytes_ = 0;
    std::size_t read_waiters_ = 0;
    std::size_t write_waiters_ = 0;
    std::size_t producer_waiters_ = 0;
    bool production_paused_ = false;
    State state_ = State::Open;
    std::error_code failure_;
};
