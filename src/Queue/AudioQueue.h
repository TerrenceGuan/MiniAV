#pragma once

#include "Audio/AudioBuffer.h"
#include "Queue/BoundedQueue.h"

#include <cstddef>
#include <memory>

class AudioQueue
{
public:
    AudioQueue(
        std::size_t max_items,
        std::size_t high_watermark_bytes,
        std::size_t low_watermark_bytes,
        double high_watermark_duration_seconds,
        double low_watermark_duration_seconds);

    AudioQueue(const AudioQueue&) = delete;
    AudioQueue& operator=(const AudioQueue&) = delete;
    AudioQueue(AudioQueue&&) = delete;
    AudioQueue& operator=(AudioQueue&&) = delete;

    QueuePushResult push(std::unique_ptr<AudioBuffer> buffer);
    QueuePopResult pop(std::unique_ptr<AudioBuffer>& buffer);

    void finish();
    void cancel();
    void clear();

    bool empty();
    QueueMetrics metrics() const;

private:
    static std::size_t buffer_size_bytes(const AudioBuffer* buffer);
    static double buffer_duration_seconds(const AudioBuffer* buffer);

    BoundedQueue<std::unique_ptr<AudioBuffer>> queue_;
};
