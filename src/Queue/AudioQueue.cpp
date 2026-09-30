#include "Queue/AudioQueue.h"

#include <algorithm>

AudioQueue::AudioQueue(
    std::size_t max_items,
    std::size_t high_watermark_bytes,
    std::size_t low_watermark_bytes,
    double high_watermark_duration_seconds,
    double low_watermark_duration_seconds)
    : max_items_(max_items),
      high_watermark_bytes_(high_watermark_bytes),
      low_watermark_bytes_(
          std::min(
              low_watermark_bytes,
              high_watermark_bytes)),
      high_watermark_duration_seconds_(
          high_watermark_duration_seconds),
      low_watermark_duration_seconds_(
          std::min(
              low_watermark_duration_seconds,
              high_watermark_duration_seconds))
{
}

std::size_t AudioQueue::buffer_size_bytes(
    const AudioBuffer* buffer)
{
    if(!buffer)
    {
        return 0;
    }

    return buffer->data.size();
}

double AudioQueue::buffer_duration_seconds(
    const AudioBuffer* buffer)
{
    if(!buffer ||
       buffer->sample_rate <= 0 ||
       buffer->samples <= 0)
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

    const std::size_t buffer_bytes = buffer_size_bytes(buffer.get());

    const double buffer_duration = buffer_duration_seconds(buffer.get());

    std::unique_lock<std::mutex> lock(mutex_);

    if(!backpressure_active_ && should_enter_backpressure_locked())
    {
        backpressure_active_ = true;
    }

    if(backpressure_active_)
    {
        not_full_.wait(lock,[this]()
            {
                return state_ != QueueState::Open || can_leave_backpressure_locked();
            });

        if(state_ == QueueState::Finished)
        {
            return QueuePushResult::Finished;
        }

        if(state_ == QueueState::Cancelled)
        {
            return QueuePushResult::Cancelled;
        }

        backpressure_active_ = false;
    }

    if(state_ == QueueState::Finished)
    {
        return QueuePushResult::Finished;
    }

    if(state_ == QueueState::Cancelled)
    {
        return QueuePushResult::Cancelled;
    }

    queue_.push(std::move(buffer));

    buffered_bytes_ += buffer_bytes;

    buffered_duration_seconds_ += buffer_duration;

    peak_items_ = std::max(peak_items_, queue_.size());
    peak_buffered_bytes_ =
        std::max(peak_buffered_bytes_, buffered_bytes_);
    peak_buffered_duration_seconds_ =
        std::max(
            peak_buffered_duration_seconds_,
            buffered_duration_seconds_);

    lock.unlock();

    not_empty_.notify_one();

    return QueuePushResult::Pushed;
}

QueuePopResult AudioQueue::pop(std::unique_ptr<AudioBuffer>& buffer)
{
    buffer.reset();

    std::unique_lock<std::mutex> lock(mutex_);

    not_empty_.wait(lock,[this]()
        {
            return !queue_.empty() ||
                   state_ != QueueState::Open;
        });

    if(state_ == QueueState::Cancelled)
    {
        return QueuePopResult::Cancelled;
    }

    if(queue_.empty())
    {
        return QueuePopResult::Drained;
    }

    std::unique_ptr<AudioBuffer> item = std::move(queue_.front());

    const std::size_t buffer_bytes = buffer_size_bytes(item.get());

    const double buffer_duration = buffer_duration_seconds(item.get());

    queue_.pop();

    if(buffer_bytes <= buffered_bytes_)
    {
        buffered_bytes_ -= buffer_bytes;
    }
    else
    {
        buffered_bytes_ = 0;
    }

    buffered_duration_seconds_ -= buffer_duration;

    if(buffered_duration_seconds_ < 0.0)
    {
        buffered_duration_seconds_ = 0.0;
    }

    buffer = std::move(item);

    lock.unlock();

    not_full_.notify_all();

    return QueuePopResult::Item;
}

void AudioQueue::finish()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if(state_ != QueueState::Open)
        {
            return;
        }

        state_ = QueueState::Finished;
    }

    not_empty_.notify_all();
    not_full_.notify_all();
}

void AudioQueue::cancel()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if(state_ == QueueState::Cancelled)
        {
            return;
        }

        state_ = QueueState::Cancelled;

        while(!queue_.empty())
        {
            queue_.pop();
        }

        buffered_bytes_ = 0;
        buffered_duration_seconds_ = 0.0;
        backpressure_active_ = false;
    }

    not_empty_.notify_all();
    not_full_.notify_all();
}

void AudioQueue::clear()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);

        while(!queue_.empty())
        {
            queue_.pop();
        }

        buffered_bytes_ = 0;
        buffered_duration_seconds_ = 0.0;
        backpressure_active_ = false;
    }

    not_full_.notify_all();
}

bool AudioQueue::finished()
{
    std::lock_guard<std::mutex> lock(mutex_);

    return state_ == QueueState::Finished;
}

bool AudioQueue::empty()
{
    std::lock_guard<std::mutex> lock(mutex_);

    return queue_.empty();
}

std::size_t AudioQueue::size()
{
    std::lock_guard<std::mutex> lock(mutex_);

    return queue_.size();
}

std::size_t AudioQueue::buffered_bytes()
{
    std::lock_guard<std::mutex> lock(mutex_);

    return buffered_bytes_;
}

double AudioQueue::buffered_duration_seconds()
{
    std::lock_guard<std::mutex> lock(mutex_);

    return buffered_duration_seconds_;
}

QueueMetrics AudioQueue::metrics() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    QueueMetrics result;
    result.current_items = queue_.size();
    result.current_bytes = buffered_bytes_;
    result.peak_items = peak_items_;
    result.peak_bytes = peak_buffered_bytes_;
    result.current_duration_seconds = buffered_duration_seconds_;
    result.peak_duration_seconds = peak_buffered_duration_seconds_;
    return result;
}

bool AudioQueue::should_enter_backpressure_locked() const
{
    return queue_.size() >= max_items_ ||
           buffered_bytes_ >= high_watermark_bytes_ ||
           buffered_duration_seconds_ >=
               high_watermark_duration_seconds_;
}

bool AudioQueue::can_leave_backpressure_locked() const
{
    return queue_.size() < max_items_ &&
           buffered_bytes_ <= low_watermark_bytes_ &&
           buffered_duration_seconds_ <=
               low_watermark_duration_seconds_;
}
