#include "Queue/PacketQueue.h"

#include <algorithm>

PacketQueue::PacketQueue(
    std::size_t max_items,
    std::size_t high_watermark_bytes,
    std::size_t low_watermark_bytes)
    : max_items_(max_items),
      item_low_watermark_(max_items / 2),
      high_watermark_bytes_(high_watermark_bytes),
      low_watermark_bytes_(
          std::min(
              low_watermark_bytes,
              high_watermark_bytes))
{
}

std::size_t PacketQueue::packet_size_bytes(const AVPacket* packet)
{
    if(!packet || packet->size <= 0)
    {
        return 0;
    }

    return static_cast<std::size_t>(packet->size);
}

QueuePushResult PacketQueue::push(AVPacketPtr packet,std::uint64_t generation)
{
    if(!packet)
    {
        return QueuePushResult::Cancelled;
    }

    const std::size_t packet_bytes = packet_size_bytes(packet.get());

    std::unique_lock<std::mutex> lock(mutex_);

    if(state_ == QueueState::Finished)
    {
        return QueuePushResult::Finished;
    }

    if(state_ == QueueState::Cancelled)
    {
        return QueuePushResult::Cancelled;
    }

    PacketQueueItem item;
    item.packet = std::move(packet);
    item.generation = generation;

    queue_.push(std::move(item));

    buffered_bytes_ += packet_bytes;

    peak_items_ = std::max(peak_items_, queue_.size());
    peak_buffered_bytes_ =
        std::max(peak_buffered_bytes_, buffered_bytes_);

    lock.unlock();

    not_empty_.notify_one();

    return QueuePushResult::Pushed;
}

QueuePopResult PacketQueue::pop(AVPacketPtr& packet,std::uint64_t& generation)
{
    packet.reset();
    generation = 0;

    std::unique_lock<std::mutex> lock(mutex_);

    not_empty_.wait(lock,[this]()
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

    PacketQueueItem item = std::move(queue_.front());

    const std::size_t packet_bytes = packet_size_bytes(item.packet.get());

    queue_.pop();

    if(packet_bytes <= buffered_bytes_)
    {
        buffered_bytes_ -= packet_bytes;
    }
    else
    {
        buffered_bytes_ = 0;
    }

    packet = std::move(item.packet);
    generation = item.generation;

    lock.unlock();

    notify_space_available();

    return QueuePopResult::Item;
}

bool PacketQueue::empty()
{
    std::lock_guard<std::mutex> lock(mutex_);

    return queue_.empty();
}

void PacketQueue::finish()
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

    notify_space_available();
}

void PacketQueue::cancel()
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
    }

    not_empty_.notify_all();

    notify_space_available();
}

void PacketQueue::clear()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);

        while(!queue_.empty())
        {
            queue_.pop();
        }

        buffered_bytes_ = 0;
    }

    notify_space_available();
}

void PacketQueue::on_packet(AVPacketPtr packet)
{
    push(std::move(packet), 0);
}

std::size_t PacketQueue::size()
{
    std::lock_guard<std::mutex> lock(mutex_);

    return queue_.size();
}

std::size_t PacketQueue::buffered_bytes()
{
    std::lock_guard<std::mutex> lock(mutex_);

    return buffered_bytes_;
}

QueueMetrics PacketQueue::metrics() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    QueueMetrics result;
    result.current_items = queue_.size();
    result.current_bytes = buffered_bytes_;
    result.peak_items = peak_items_;
    result.peak_bytes = peak_buffered_bytes_;
    return result;
}

bool PacketQueue::reached_item_soft_limit()
{
    std::lock_guard<std::mutex> lock(mutex_);

    return queue_.size() >= max_items_;
}

bool PacketQueue::below_item_low_watermark()
{
    std::lock_guard<std::mutex> lock(mutex_);

    return queue_.size() <= item_low_watermark_;
}

bool PacketQueue::reached_high_watermark()
{
    std::lock_guard<std::mutex> lock(mutex_);

    return buffered_bytes_ >= high_watermark_bytes_;
}

bool PacketQueue::below_low_watermark()
{
    std::lock_guard<std::mutex> lock(mutex_);

    return buffered_bytes_ <= low_watermark_bytes_;
}

void PacketQueue::set_space_available_callback(std::function<void()> callback)
{
    std::lock_guard<std::mutex> lock(mutex_);

    space_available_callback_ = std::move(callback);
}

void PacketQueue::notify_space_available()
{
    std::function<void()> callback;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        callback = space_available_callback_;
    }

    // 锁外执行 callback，避免 PacketQueue mutex 与
    // PacketDispatcher backpressure mutex 形成锁嵌套。
    if(callback)
    {
        callback();
    }
}

QueuePushResult PacketQueue::push(AVPacketPtr packet)
{
    return push(std::move(packet), 0);
}

QueuePopResult PacketQueue::pop(AVPacketPtr& packet)
{
    std::uint64_t ignored_generation = 0;

    return pop(packet, ignored_generation);
}
