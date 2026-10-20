#pragma once

#include "Ffmpeg/FfmpegWrapper.h"
#include "Queue/BoundedQueue.h"

#include <cstddef>
#include <cstdint>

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

    FrameQueue(const FrameQueue&) = delete;
    FrameQueue& operator=(const FrameQueue&) = delete;
    FrameQueue(FrameQueue&&) = delete;
    FrameQueue& operator=(FrameQueue&&) = delete;

    QueuePushResult push(AVFramePtr frame, std::uint64_t generation);
    QueuePopResult pop(AVFramePtr& frame, std::uint64_t& generation);

    void finish();
    void cancel();
    void clear();

    bool empty();
    QueueMetrics metrics() const;

private:
    static std::size_t frame_size_bytes(const AVFrame* frame);

    BoundedQueue<FrameQueueItem> queue_;
};
