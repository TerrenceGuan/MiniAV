#include "Queue/FrameQueue.h"

extern "C"
{
#include <libavutil/imgutils.h>
#include <libavutil/pixfmt.h>
}

#include <utility>

namespace
{
BoundedQueueLimits make_limits(
    std::size_t max_items,
    std::size_t high_watermark_bytes,
    std::size_t low_watermark_bytes)
{
    BoundedQueueLimits limits;
    limits.max_items = max_items;
    limits.high_watermark_bytes = high_watermark_bytes;
    limits.low_watermark_bytes = low_watermark_bytes;
    limits.block_producer = true;
    return limits;
}
}

FrameQueue::FrameQueue(
    std::size_t max_items,
    std::size_t high_watermark_bytes,
    std::size_t low_watermark_bytes)
    : queue_(
          make_limits(
              max_items,
              high_watermark_bytes,
              low_watermark_bytes),
          [](const FrameQueueItem& item)
          {
              QueueItemMeasurement measurement;
              measurement.bytes = frame_size_bytes(item.frame.get());
              return measurement;
          })
{
}

std::size_t FrameQueue::frame_size_bytes(const AVFrame* frame)
{
    if(!frame || frame->width <= 0 || frame->height <= 0 || frame->format < 0)
    {
        return 0;
    }

    const int size = av_image_get_buffer_size(
        static_cast<AVPixelFormat>(frame->format),
        frame->width,
        frame->height,
        1);

    return size > 0 ? static_cast<std::size_t>(size) : 0;
}

QueuePushResult FrameQueue::push(AVFramePtr frame, std::uint64_t generation)
{
    if(!frame)
    {
        return QueuePushResult::Cancelled;
    }

    FrameQueueItem item;
    item.frame = std::move(frame);
    item.generation = generation;
    return queue_.push(std::move(item));
}

QueuePopResult FrameQueue::pop(AVFramePtr& frame, std::uint64_t& generation)
{
    frame.reset();
    generation = 0;

    FrameQueueItem item;
    const QueuePopResult result = queue_.pop(item);

    if(result == QueuePopResult::Item)
    {
        frame = std::move(item.frame);
        generation = item.generation;
    }

    return result;
}

void FrameQueue::finish() { queue_.finish(); }
void FrameQueue::cancel() { queue_.cancel(); }
void FrameQueue::clear() { queue_.clear(); }
bool FrameQueue::empty() { return queue_.empty(); }
QueueMetrics FrameQueue::metrics() const { return queue_.metrics(); }
