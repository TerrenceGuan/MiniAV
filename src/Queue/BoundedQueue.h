#pragma once

#include "Queue/QueueMetrics.h"
#include "Queue/QueueStatus.h"

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <limits>
#include <mutex>
#include <queue>
#include <utility>

struct QueueItemMeasurement
{
    std::size_t bytes = 0;
    double duration_seconds = 0.0;
};

struct BoundedQueueLimits
{
    std::size_t max_items = std::numeric_limits<std::size_t>::max();
    std::size_t high_watermark_bytes =
        std::numeric_limits<std::size_t>::max();
    std::size_t low_watermark_bytes =
        std::numeric_limits<std::size_t>::max();
    double high_watermark_duration_seconds =
        std::numeric_limits<double>::max();
    double low_watermark_duration_seconds =
        std::numeric_limits<double>::max();
    bool block_producer = true;
};

// Shared queue mechanics for PacketQueue, FrameQueue and AudioQueue. The
// wrappers retain their media-specific item types and public contracts.
template<typename Item>
class BoundedQueue
{
public:
    using Measure = std::function<QueueItemMeasurement(const Item&)>;
    using SpaceAvailableCallback = std::function<void()>;

    BoundedQueue(BoundedQueueLimits limits, Measure measure)
        : limits_(normalize(std::move(limits))),
          measure_(std::move(measure))
    {
    }

    BoundedQueue(const BoundedQueue&) = delete;
    BoundedQueue& operator=(const BoundedQueue&) = delete;
    BoundedQueue(BoundedQueue&&) = delete;
    BoundedQueue& operator=(BoundedQueue&&) = delete;

    QueuePushResult push(Item item)
    {
        const QueueItemMeasurement measurement = measure_(item);
        std::unique_lock<std::mutex> lock(mutex_);

        if(limits_.block_producer)
        {
            if(!backpressure_active_ && should_enter_backpressure_locked())
            {
                backpressure_active_ = true;
            }

            if(backpressure_active_)
            {
                not_full_.wait(lock, [this]()
                {
                    return state_ != QueueState::Open ||
                           can_leave_backpressure_locked();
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
        }

        if(state_ == QueueState::Finished)
        {
            return QueuePushResult::Finished;
        }

        if(state_ == QueueState::Cancelled)
        {
            return QueuePushResult::Cancelled;
        }

        queue_.push(std::move(item));
        buffered_bytes_ += measurement.bytes;
        buffered_duration_seconds_ += measurement.duration_seconds;
        peak_items_ = std::max(peak_items_, queue_.size());
        peak_buffered_bytes_ =
            std::max(peak_buffered_bytes_, buffered_bytes_);
        peak_buffered_duration_seconds_ = std::max(
            peak_buffered_duration_seconds_,
            buffered_duration_seconds_);

        lock.unlock();
        not_empty_.notify_one();
        return QueuePushResult::Pushed;
    }

    QueuePopResult pop(Item& item)
    {
        std::unique_lock<std::mutex> lock(mutex_);

        not_empty_.wait(lock, [this]()
        {
            return !queue_.empty() || state_ != QueueState::Open;
        });

        if(state_ == QueueState::Cancelled)
        {
            return QueuePopResult::Cancelled;
        }

        if(queue_.empty())
        {
            return QueuePopResult::Drained;
        }

        Item next = std::move(queue_.front());
        const QueueItemMeasurement measurement = measure_(next);
        queue_.pop();
        subtract_measurement_locked(measurement);
        item = std::move(next);

        const SpaceAvailableCallback callback = space_available_callback_;
        lock.unlock();
        not_full_.notify_all();
        notify_space_available(callback);
        return QueuePopResult::Item;
    }

    void finish()
    {
        SpaceAvailableCallback callback;

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if(state_ != QueueState::Open)
            {
                return;
            }

            state_ = QueueState::Finished;
            callback = space_available_callback_;
        }

        not_empty_.notify_all();
        not_full_.notify_all();
        notify_space_available(callback);
    }

    void cancel()
    {
        SpaceAvailableCallback callback;

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if(state_ == QueueState::Cancelled)
            {
                return;
            }

            state_ = QueueState::Cancelled;
            clear_locked();
            callback = space_available_callback_;
        }

        not_empty_.notify_all();
        not_full_.notify_all();
        notify_space_available(callback);
    }

    void clear()
    {
        SpaceAvailableCallback callback;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            clear_locked();
            callback = space_available_callback_;
        }

        not_full_.notify_all();
        notify_space_available(callback);
    }

    bool empty() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.empty();
    }

    bool finished() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return state_ == QueueState::Finished;
    }

    std::size_t size() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size();
    }

    std::size_t buffered_bytes() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return buffered_bytes_;
    }

    double buffered_duration_seconds() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return buffered_duration_seconds_;
    }

    QueueMetrics metrics() const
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

    bool reached_item_limit() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size() >= limits_.max_items;
    }

    bool below_item_low_watermark() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size() <= limits_.max_items / 2;
    }

    bool reached_high_watermark() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return buffered_bytes_ >= limits_.high_watermark_bytes;
    }

    bool below_low_watermark() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return buffered_bytes_ <= limits_.low_watermark_bytes;
    }

    void set_space_available_callback(SpaceAvailableCallback callback)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        space_available_callback_ = std::move(callback);
    }

private:
    static BoundedQueueLimits normalize(BoundedQueueLimits limits)
    {
        limits.low_watermark_bytes = std::min(
            limits.low_watermark_bytes,
            limits.high_watermark_bytes);
        limits.low_watermark_duration_seconds = std::min(
            limits.low_watermark_duration_seconds,
            limits.high_watermark_duration_seconds);
        return limits;
    }

    bool should_enter_backpressure_locked() const
    {
        return queue_.size() >= limits_.max_items ||
               buffered_bytes_ >= limits_.high_watermark_bytes ||
               buffered_duration_seconds_ >=
                   limits_.high_watermark_duration_seconds;
    }

    bool can_leave_backpressure_locked() const
    {
        return queue_.size() < limits_.max_items &&
               buffered_bytes_ <= limits_.low_watermark_bytes &&
               buffered_duration_seconds_ <=
                   limits_.low_watermark_duration_seconds;
    }

    void subtract_measurement_locked(const QueueItemMeasurement& measurement)
    {
        if(measurement.bytes <= buffered_bytes_)
        {
            buffered_bytes_ -= measurement.bytes;
        }
        else
        {
            buffered_bytes_ = 0;
        }

        buffered_duration_seconds_ -= measurement.duration_seconds;

        if(buffered_duration_seconds_ < 0.0)
        {
            buffered_duration_seconds_ = 0.0;
        }
    }

    void clear_locked()
    {
        while(!queue_.empty())
        {
            queue_.pop();
        }

        buffered_bytes_ = 0;
        buffered_duration_seconds_ = 0.0;
        backpressure_active_ = false;
    }

    static void notify_space_available(
        const SpaceAvailableCallback& callback)
    {
        if(callback)
        {
            callback();
        }
    }

private:
    BoundedQueueLimits limits_;
    Measure measure_;
    std::queue<Item> queue_;

    std::size_t buffered_bytes_ = 0;
    std::size_t peak_items_ = 0;
    std::size_t peak_buffered_bytes_ = 0;
    double buffered_duration_seconds_ = 0.0;
    double peak_buffered_duration_seconds_ = 0.0;
    bool backpressure_active_ = false;
    QueueState state_ = QueueState::Open;

    mutable std::mutex mutex_;
    std::condition_variable not_empty_;
    std::condition_variable not_full_;
    SpaceAvailableCallback space_available_callback_;
};
