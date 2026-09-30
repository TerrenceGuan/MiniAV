#pragma once

#include "Audio/AudioBuffer.h"
#include "Queue/QueueStatus.h"
#include "Queue/QueueMetrics.h"

#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <queue>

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

    bool finished();

    bool empty();

    std::size_t size();

    std::size_t buffered_bytes();

    double buffered_duration_seconds();

    QueueMetrics metrics() const;

  private:
    static std::size_t buffer_size_bytes(
        const AudioBuffer* buffer);

    static double buffer_duration_seconds(
        const AudioBuffer* buffer);

    bool should_enter_backpressure_locked() const;

    bool can_leave_backpressure_locked() const;

    QueueState state_ = QueueState::Open;

    std::queue<std::unique_ptr<AudioBuffer>> queue_;

    std::size_t max_items_;

    std::size_t buffered_bytes_ = 0;

    std::size_t peak_items_ = 0;

    std::size_t peak_buffered_bytes_ = 0;

    double buffered_duration_seconds_ = 0.0;

    double peak_buffered_duration_seconds_ = 0.0;

    std::size_t high_watermark_bytes_;

    std::size_t low_watermark_bytes_;

    double high_watermark_duration_seconds_;

    double low_watermark_duration_seconds_;

    bool backpressure_active_ = false;

    mutable std::mutex mutex_;

    std::condition_variable not_empty_;

    std::condition_variable not_full_;
};
