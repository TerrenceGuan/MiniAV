#include "Queue/FrameQueue.h"
extern "C"
{
#include <libavutil/imgutils.h>
#include <libavutil/pixfmt.h>
}


#include <algorithm>

FrameQueue::FrameQueue(
    std::size_t max_items,
    std::size_t high_watermark_bytes,
    std::size_t low_watermark_bytes)
    : max_items_(max_items),
      high_watermark_bytes_(high_watermark_bytes),
      low_watermark_bytes_(
          std::min(
              low_watermark_bytes,
              high_watermark_bytes))
{
}

std::size_t FrameQueue::frame_size_bytes(
    const AVFrame* frame)
{
    if(!frame ||
       frame->width <= 0 ||
       frame->height <= 0 ||
       frame->format < 0)
    {
        return 0;
    }

    const auto pixel_format = static_cast<AVPixelFormat>(frame->format);

    const int size = av_image_get_buffer_size(
        pixel_format,
        frame->width,
        frame->height,
        1);

    if(size <= 0)
    {
        return 0;
    }

    return static_cast<std::size_t>(size);
}

QueuePushResult FrameQueue::push(AVFramePtr frame,std::uint64_t generation)
{
    if(!frame)
    {
        return QueuePushResult::Cancelled;
    }

    const std::size_t frame_bytes = frame_size_bytes(frame.get());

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

    FrameQueueItem item;
    item.frame = std::move(frame);
    item.generation = generation;

    queue_.push(std::move(item));

    buffered_bytes_ += frame_bytes;

    peak_items_ = std::max(peak_items_, queue_.size());
    peak_buffered_bytes_ =
        std::max(peak_buffered_bytes_, buffered_bytes_);

    lock.unlock();

    not_empty_.notify_one();

    return QueuePushResult::Pushed;
}

QueuePushResult FrameQueue::push(AVFramePtr frame)
{
    return push(std::move(frame), 0);
}

QueuePopResult FrameQueue::pop(AVFramePtr& frame,std::uint64_t& generation)
{
    frame.reset();
    generation = 0;

    std::unique_lock<std::mutex> lock(mutex_);

    not_empty_.wait(
        lock,
        [this]()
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

    FrameQueueItem item =
        std::move(queue_.front());

    const std::size_t frame_bytes =
        frame_size_bytes(item.frame.get());

    queue_.pop();

    if(frame_bytes <= buffered_bytes_)
    {
        buffered_bytes_ -= frame_bytes;
    }
    else
    {
        buffered_bytes_ = 0;
    }

    frame = std::move(item.frame);
    generation = item.generation;

    lock.unlock();

    not_full_.notify_all();

    return QueuePopResult::Item;
}

QueuePopResult FrameQueue::pop(AVFramePtr& frame)
{
    std::uint64_t ignored_generation = 0;

    return pop(frame, ignored_generation);
}

void FrameQueue::finish()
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

void FrameQueue::cancel()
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
        backpressure_active_ = false;
    }

    not_empty_.notify_all();
    not_full_.notify_all();
}

void FrameQueue::clear()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);

        while(!queue_.empty())
        {
            queue_.pop();
        }

        buffered_bytes_ = 0;
        backpressure_active_ = false;
    }

    not_full_.notify_all();
}

bool FrameQueue::empty()
{
    std::lock_guard<std::mutex> lock(mutex_);

    return queue_.empty();
}

bool FrameQueue::finished()
{
    std::lock_guard<std::mutex> lock(mutex_);

    return state_ == QueueState::Finished;
}

std::size_t FrameQueue::size()
{
    std::lock_guard<std::mutex> lock(mutex_);

    return queue_.size();
}

std::size_t FrameQueue::buffered_bytes()
{
    std::lock_guard<std::mutex> lock(mutex_);

    return buffered_bytes_;
}

QueueMetrics FrameQueue::metrics() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    QueueMetrics result;
    result.current_items = queue_.size();
    result.current_bytes = buffered_bytes_;
    result.peak_items = peak_items_;
    result.peak_bytes = peak_buffered_bytes_;
    return result;
}

bool FrameQueue::should_enter_backpressure_locked() const
{
    return queue_.size() >= max_items_ ||
           buffered_bytes_ >= high_watermark_bytes_;
}

bool FrameQueue::can_leave_backpressure_locked() const
{
    return queue_.size() < max_items_ &&
           buffered_bytes_ <= low_watermark_bytes_;
}
