#pragma once

#include "Pipeline/PacketSink.h"
#include "Queue/QueueStatus.h"
#include "Queue/QueueMetrics.h"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <queue>

struct PacketQueueItem
{
    AVPacketPtr packet;
    std::uint64_t generation = 0;
};

class PacketQueue : public PacketSink
{
  public:
    PacketQueue(std::size_t max_items,std::size_t high_watermark_bytes,std::size_t low_watermark_bytes);

    PacketQueue(const PacketQueue&) = delete;
    PacketQueue& operator=(const PacketQueue&) = delete;
    PacketQueue(PacketQueue&&) = delete;
    PacketQueue& operator=(PacketQueue&&) = delete;

    ~PacketQueue() = default;

    void on_packet(AVPacketPtr packet) override;

    QueuePushResult push(AVPacketPtr packet,std::uint64_t generation);

    QueuePopResult pop(AVPacketPtr& packet,std::uint64_t& generation);

    QueuePushResult push(AVPacketPtr packet);

    QueuePopResult pop(AVPacketPtr& packet);

    void finish();

    void cancel();

    void clear();

    bool empty();

    std::size_t size();

    std::size_t buffered_bytes();

    //指标
    QueueMetrics metrics() const;

    bool reached_item_soft_limit();

    bool below_item_low_watermark();

    bool reached_high_watermark();

    bool below_low_watermark();

    void set_space_available_callback(std::function<void()> callback);

  private:
    static std::size_t packet_size_bytes(const AVPacket* packet);

    void notify_space_available();

    std::queue<PacketQueueItem> queue_;

    std::size_t max_items_;

    std::size_t item_low_watermark_;

    std::size_t buffered_bytes_ = 0;

    std::size_t peak_items_ = 0;

    std::size_t peak_buffered_bytes_ = 0;

    std::size_t high_watermark_bytes_;

    std::size_t low_watermark_bytes_;

    mutable std::mutex mutex_;

    std::condition_variable not_empty_;

    std::function<void()> space_available_callback_;

    QueueState state_ = QueueState::Open;
};
