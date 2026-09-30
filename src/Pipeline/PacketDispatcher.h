#pragma once

#include "Pipeline/PacketSink.h"
#include "Queue/PacketQueue.h"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>

class PacketDispatcher : public PacketSink
{
public:
    PacketDispatcher(
        PacketQueue* video_queue,
        PacketQueue* audio_queue,
        std::size_t global_high_watermark_bytes,
        std::size_t global_low_watermark_bytes);

    ~PacketDispatcher();

    PacketDispatcher(const PacketDispatcher&) = delete;
    PacketDispatcher& operator=(const PacketDispatcher&) = delete;
    PacketDispatcher(PacketDispatcher&&) = delete;
    PacketDispatcher& operator=(PacketDispatcher&&) = delete;

    void on_packet(AVPacketPtr packet) override;

    void set_stream_index(int video_index,int audio_index);

    void request_stop();

    void request_interrupt();

    void clear_interrupt();

    void set_generation(std::uint64_t generation);

private:
    bool wait_for_capacity(int stream_index);

    bool should_enter_backpressure(int stream_index);

    bool can_rescue_sparse_stream(int stream_index);

    bool can_leave_backpressure();

    bool all_active_streams_high();

    bool all_active_streams_low();

    std::size_t total_buffered_bytes();

private:
    bool stop_requested_ = false;

    bool interrupt_requested_ = false;

    bool backpressure_active_ = false;

    int video_stream_index_ = -1;
    int audio_stream_index_ = -1;

    std::uint64_t generation_ = 0;

    std::size_t global_high_watermark_bytes_;
    std::size_t global_low_watermark_bytes_;

    PacketQueue* video_queue_ = nullptr;
    PacketQueue* audio_queue_ = nullptr;

    std::mutex backpressure_mutex_;
    std::condition_variable backpressure_changed_;
};