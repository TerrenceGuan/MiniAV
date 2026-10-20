#pragma once

#include "Ffmpeg/FfmpegWrapper.h"
#include "Queue/BoundedQueue.h"

#include <cstddef>
#include <cstdint>
#include <functional>

struct PacketQueueItem
{
    AVPacketPtr packet;
    std::uint64_t generation = 0;
};

class PacketQueue
{
public:
    PacketQueue(
        std::size_t max_items,
        std::size_t high_watermark_bytes,
        std::size_t low_watermark_bytes);

    PacketQueue(const PacketQueue&) = delete;
    PacketQueue& operator=(const PacketQueue&) = delete;
    PacketQueue(PacketQueue&&) = delete;
    PacketQueue& operator=(PacketQueue&&) = delete;

    QueuePushResult push(AVPacketPtr packet, std::uint64_t generation);
    QueuePopResult pop(AVPacketPtr& packet, std::uint64_t& generation);

    void finish();
    void cancel();
    void clear();

    bool empty();
    std::size_t size();
    std::size_t buffered_bytes();
    QueueMetrics metrics() const;

    bool reached_item_soft_limit();
    bool below_item_low_watermark();
    bool reached_high_watermark();
    bool below_low_watermark();

    void set_space_available_callback(std::function<void()> callback);

private:
    static std::size_t packet_size_bytes(const AVPacket* packet);

    BoundedQueue<PacketQueueItem> queue_;
};
