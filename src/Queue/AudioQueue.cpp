#include "Queue/AudioQueue.h"

#include <utility>

namespace
{
BoundedQueueLimits make_limits(
    std::size_t max_items,
    std::size_t high_watermark_bytes,
    std::size_t low_watermark_bytes,
    double high_watermark_duration_seconds,
    double low_watermark_duration_seconds)
{
    BoundedQueueLimits limits;
    limits.max_items = max_items;
    limits.high_watermark_bytes = high_watermark_bytes;
    limits.low_watermark_bytes = low_watermark_bytes;
    limits.high_watermark_duration_seconds = high_watermark_duration_seconds;
    limits.low_watermark_duration_seconds = low_watermark_duration_seconds;
    limits.block_producer = true;
    return limits;
}
}

AudioQueue::AudioQueue(
    std::size_t max_items,
    std::size_t high_watermark_bytes,
    std::size_t low_watermark_bytes,
    double high_watermark_duration_seconds,
    double low_watermark_duration_seconds)
    : queue_(
          make_limits(
              max_items,
              high_watermark_bytes,
              low_watermark_bytes,
              high_watermark_duration_seconds,
              low_watermark_duration_seconds),
          [](const std::unique_ptr<AudioBuffer>& buffer)
          {
              QueueItemMeasurement measurement;
              measurement.bytes = buffer_size_bytes(buffer.get());
              measurement.duration_seconds =
                  buffer_duration_seconds(buffer.get());
              return measurement;
          })
{
}

std::size_t AudioQueue::buffer_size_bytes(const AudioBuffer* buffer)
{
    return buffer ? buffer->data.size() : 0;
}

double AudioQueue::buffer_duration_seconds(const AudioBuffer* buffer)
{
    if(!buffer || buffer->sample_rate <= 0 || buffer->samples <= 0)
    {
        return 0.0;
    }

    return static_cast<double>(buffer->samples) /
           static_cast<double>(buffer->sample_rate);
}

QueuePushResult AudioQueue::push(std::unique_ptr<AudioBuffer> buffer)
{
    if(!buffer)
    {
        return QueuePushResult::Cancelled;
    }

    return queue_.push(std::move(buffer));
}

QueuePopResult AudioQueue::pop(std::unique_ptr<AudioBuffer>& buffer)
{
    buffer.reset();
    return queue_.pop(buffer);
}

void AudioQueue::finish() { queue_.finish(); }
void AudioQueue::cancel() { queue_.cancel(); }
void AudioQueue::clear() { queue_.clear(); }
bool AudioQueue::empty() { return queue_.empty(); }
QueueMetrics AudioQueue::metrics() const { return queue_.metrics(); }
