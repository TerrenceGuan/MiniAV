#include "Pipeline/PacketDispatcher.h"

#include "Common/Logger.h"

#include <algorithm>
#include <libavcodec/avcodec.h>

PacketDispatcher::PacketDispatcher(
    PacketQueue* video_queue,
    PacketQueue* audio_queue,
    std::size_t global_high_watermark_bytes,
    std::size_t global_low_watermark_bytes)
    : global_high_watermark_bytes_(global_high_watermark_bytes),
      global_low_watermark_bytes_(
          std::min(
              global_low_watermark_bytes,
              global_high_watermark_bytes)),
      video_queue_(video_queue),
      audio_queue_(audio_queue)
{
    auto notify_backpressure_changed = [this]()
    {
        std::lock_guard<std::mutex> lock(backpressure_mutex_);

        backpressure_changed_.notify_all();
    };

    video_queue_->set_space_available_callback(
        notify_backpressure_changed);

    audio_queue_->set_space_available_callback(
        notify_backpressure_changed);
}

PacketDispatcher::~PacketDispatcher()
{
    if(video_queue_)
    {
        video_queue_->set_space_available_callback({});
    }

    if(audio_queue_)
    {
        audio_queue_->set_space_available_callback({});
    }
}

void PacketDispatcher::on_packet(AVPacketPtr packet)
{
    if(!packet)
    {
        return;
    }

    if(packet->stream_index != video_stream_index_ && packet->stream_index != audio_stream_index_)
    {
        return;
    }

    if(!wait_for_capacity(packet->stream_index))
    {
        return;
    }

    std::uint64_t generation = 0;

    {
        std::lock_guard<std::mutex> lock(backpressure_mutex_);

        generation = generation_;
    }

    if(packet->stream_index == video_stream_index_)
    {
        LOG_DEBUG("dispatch packet stream=" + std::to_string(packet->stream_index));

        video_queue_->push(std::move(packet), generation);
    }
    else if(packet->stream_index == audio_stream_index_)
    {
        LOG_DEBUG("dispatch packet stream=" + std::to_string(packet->stream_index));

        audio_queue_->push(std::move(packet), generation);
    }
}

void PacketDispatcher::set_stream_index(int video_index, int audio_index)
{
    video_stream_index_ = video_index;
    audio_stream_index_ = audio_index;
}

void PacketDispatcher::request_stop()
{
    {
        std::lock_guard<std::mutex> lock(backpressure_mutex_);

        stop_requested_ = true;
    }

    backpressure_changed_.notify_all();
}

void PacketDispatcher::request_interrupt()
{
    {
        std::lock_guard<std::mutex> lock(backpressure_mutex_);

        interrupt_requested_ = true;
    }

    backpressure_changed_.notify_all();
}

void PacketDispatcher::clear_interrupt()
{
    std::lock_guard<std::mutex> lock(backpressure_mutex_);

    interrupt_requested_ = false;
}

void PacketDispatcher::set_generation(std::uint64_t generation)
{
    std::lock_guard<std::mutex> lock(backpressure_mutex_);

    generation_ = generation;
}

bool PacketDispatcher::wait_for_capacity(int stream_index)
{
    std::unique_lock<std::mutex> lock(backpressure_mutex_);

    if(stop_requested_ || interrupt_requested_)
    {
        return false;
    }

    // 如果 backpressure 已经处于 active 状态，
    // 仍允许完全为空的目标稀疏流获得一次 admission。
    if(backpressure_active_ && total_buffered_bytes() >=
        global_high_watermark_bytes_ && can_rescue_sparse_stream(stream_index))
    {
        return true;
    }

    if(!backpressure_active_ && should_enter_backpressure(stream_index))
    {
        backpressure_active_ = true;

        LOG_DEBUG(
            "Demux backpressure entered: "
            "videoPackets=" +
            std::to_string(video_queue_->size()) +
            ", videoBytes=" +
            std::to_string(
                video_queue_->buffered_bytes()) +
            ", audioPackets=" +
            std::to_string(audio_queue_->size()) +
            ", audioBytes=" +
            std::to_string(
                audio_queue_->buffered_bytes()) +
            ", totalBytes=" +
            std::to_string(
                total_buffered_bytes()));
    }

    if(!backpressure_active_)
    {
        return !stop_requested_ &&
               !interrupt_requested_;
    }

    backpressure_changed_.wait(lock,[this]()
        {
            if(stop_requested_ || interrupt_requested_)
            {
                return true;
            }

            return can_leave_backpressure();
        });

    if(stop_requested_ || interrupt_requested_)
    {
        return false;
    }

    backpressure_active_ = false;

    LOG_DEBUG(
        "Demux backpressure released: "
        "videoBytes=" +
        std::to_string(
            video_queue_->buffered_bytes()) +
        ", audioBytes=" +
        std::to_string(
            audio_queue_->buffered_bytes()) +
        ", totalBytes=" +
        std::to_string(
            total_buffered_bytes()));

    return true;
}

bool PacketDispatcher::can_rescue_sparse_stream(
    int stream_index)
{
    PacketQueue* target_queue = nullptr;

    if(stream_index == video_stream_index_)
    {
        target_queue = video_queue_;
    }
    else if(stream_index == audio_stream_index_)
    {
        target_queue = audio_queue_;
    }
    else
    {
        return false;
    }

    // 只有目标流完全没有已缓存 packet 时，
    // 才允许在 global pressure 下放行一个 packet。
    //
    // 这样可以避免一个 dominant stream 占满全局预算后，
    // 把当前刚到达的稀疏流 packet 一起饿死。
    return target_queue->empty();
}

bool PacketDispatcher::should_enter_backpressure(
    int stream_index)
{
    if(all_active_streams_high())
    {
        return true;
    }

    if(total_buffered_bytes() <
       global_high_watermark_bytes_)
    {
        return false;
    }

    // Global budget 已达到 high。
    //
    // 如果当前 packet 属于一个完全为空的稀疏流，
    // 允许它获得一次有限的 admission，避免被另一条流
    // 独占 global budget 后完全饿死。
    if(can_rescue_sparse_stream(stream_index))
    {
        return false;
    }

    return true;
}

bool PacketDispatcher::can_leave_backpressure()
{
    const bool global_low = total_buffered_bytes() <= global_low_watermark_bytes_;

    return global_low && all_active_streams_low();
}

bool PacketDispatcher::all_active_streams_high()
{
    const bool video_high =
        video_stream_index_ < 0 ||
        video_queue_->reached_high_watermark() ||
        video_queue_->reached_item_soft_limit();

    const bool audio_high =
        audio_stream_index_ < 0 ||
        audio_queue_->reached_high_watermark() ||
        audio_queue_->reached_item_soft_limit();

    return video_high && audio_high;
}

bool PacketDispatcher::all_active_streams_low()
{
    const bool video_low =
        video_stream_index_ < 0 ||
        (video_queue_->below_low_watermark() &&
         video_queue_->below_item_low_watermark());

    const bool audio_low =
        audio_stream_index_ < 0 ||
        (audio_queue_->below_low_watermark() &&
         audio_queue_->below_item_low_watermark());

    return video_low && audio_low;
}

std::size_t PacketDispatcher::total_buffered_bytes()
{
    return video_queue_->buffered_bytes() + audio_queue_->buffered_bytes();
}