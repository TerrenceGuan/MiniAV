#pragma once

#include "Ffmpeg/FfmpegWrapper.h"
#include "Queue/QueueStatus.h"
#include "Queue/QueueMetrics.h"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <queue>

struct FrameQueueItem
{
    AVFramePtr frame;
    std::uint64_t generation = 0;
};

class FrameQueue
{
  public:
    FrameQueue(
        std::size_t max_items,
        std::size_t high_watermark_bytes,
        std::size_t low_watermark_bytes);

    ~FrameQueue() = default;

    FrameQueue(const FrameQueue&) = delete;
    FrameQueue& operator=(const FrameQueue&) = delete;
    FrameQueue(FrameQueue&&) = delete;
    FrameQueue& operator=(FrameQueue&&) = delete;

    QueuePushResult push(
        AVFramePtr frame,
        std::uint64_t generation);

    QueuePopResult pop(
        AVFramePtr& frame,
        std::uint64_t& generation);

    QueuePushResult push(AVFramePtr frame);

    QueuePopResult pop(AVFramePtr& frame);

    void finish();

    void cancel();

    void clear();

    bool empty();

    bool finished();

    std::size_t size();

    std::size_t buffered_bytes();

    QueueMetrics metrics() const;

  private:
    static std::size_t frame_size_bytes(
        const AVFrame* frame);

    bool should_enter_backpressure_locked() const;

    bool can_leave_backpressure_locked() const;

    std::queue<FrameQueueItem> queue_;

    std::size_t max_items_;

    std::size_t buffered_bytes_ = 0;

    std::size_t peak_items_ = 0;

    std::size_t peak_buffered_bytes_ = 0;

    std::size_t high_watermark_bytes_;

    std::size_t low_watermark_bytes_;

    bool backpressure_active_ = false;

    mutable std::mutex mutex_;

    std::condition_variable not_empty_;

    std::condition_variable not_full_;

    QueueState state_ = QueueState::Open;
};
