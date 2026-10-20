#include "Queue/PacketQueue.h"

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

    // Packet admission is coordinated across both streams by
    // PacketDispatcher. The shared queue still owns storage and metrics, but
    // it must not block an individual packet producer.
    limits.block_producer = false;
    return limits;
}
}

PacketQueue::PacketQueue(
    std::size_t max_items,
    std::size_t high_watermark_bytes,
    std::size_t low_watermark_bytes)
    : queue_(
          make_limits(
              max_items,
              high_watermark_bytes,
              low_watermark_bytes),
          [](const PacketQueueItem& item)
          {
              QueueItemMeasurement measurement;
              measurement.bytes = packet_size_bytes(item.packet.get());
              return measurement;
          })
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

QueuePushResult PacketQueue::push(
    AVPacketPtr packet,
    std::uint64_t generation)
{
    if(!packet)
    {
        return QueuePushResult::Cancelled;
    }

    PacketQueueItem item;
    item.packet = std::move(packet);
    item.generation = generation;
    return queue_.push(std::move(item));
}

QueuePopResult PacketQueue::pop(
    AVPacketPtr& packet,
    std::uint64_t& generation)
{
    packet.reset();
    generation = 0;

    PacketQueueItem item;
    const QueuePopResult result = queue_.pop(item);

    if(result == QueuePopResult::Item)
    {
        packet = std::move(item.packet);
        generation = item.generation;
    }

    return result;
}

void PacketQueue::finish() { queue_.finish(); }
void PacketQueue::cancel() { queue_.cancel(); }
void PacketQueue::clear() { queue_.clear(); }
bool PacketQueue::empty() { return queue_.empty(); }
std::size_t PacketQueue::size() { return queue_.size(); }
std::size_t PacketQueue::buffered_bytes() { return queue_.buffered_bytes(); }
QueueMetrics PacketQueue::metrics() const { return queue_.metrics(); }
bool PacketQueue::reached_item_soft_limit()
{
    return queue_.reached_item_limit();
}
bool PacketQueue::below_item_low_watermark()
{
    return queue_.below_item_low_watermark();
}
bool PacketQueue::reached_high_watermark()
{
    return queue_.reached_high_watermark();
}
bool PacketQueue::below_low_watermark()
{
    return queue_.below_low_watermark();
}
void PacketQueue::set_space_available_callback(
    std::function<void()> callback)
{
    queue_.set_space_available_callback(std::move(callback));
}
