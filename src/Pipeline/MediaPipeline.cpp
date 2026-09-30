#include "Audio/SdlAudioOutput.h"
#include "Common/Status.h"
#include "Video/SdlVideoOutput.h"
#include "Common/Logger.h"
#include "Pipeline/MediaPipeline.h"
#include "Media/MediaUtils.h"
#include "Queue/QueueStatus.h"

#include <libavutil/frame.h>
#include <libavutil/samplefmt.h>

#include <chrono>
#include <mutex>
#include <cmath>

namespace
{
    const char* player_state_name(PlayerState state)
    {
        switch(state)
        {
        case PlayerState::Idle:
            return "Idle";
        case PlayerState::Opening:
            return "Opening";
        case PlayerState::Opened:
            return "Opened";
        case PlayerState::Ready:
            return "Ready";
        case PlayerState::Preparing:
            return "Preparing";
        case PlayerState::Playing:
            return "Playing";
        case PlayerState::Paused:
            return "Paused";
        case PlayerState::Seeking:
            return "Seeking";
        case PlayerState::Stopping:
            return "Stopping";
        case PlayerState::Stopped:
            return "Stopped";
        case PlayerState::Completed:
            return "Completed";
        case PlayerState::Error:
            return "Error";
        }

        return "Unknown";
    }
    constexpr std::size_t kMiB = 1024 * 1024;

    constexpr std::size_t kVideoPacketMaxItems = 200;
    constexpr std::size_t kAudioPacketMaxItems = 400;

    constexpr std::size_t kVideoPacketHighBytes = 8 * kMiB;
    constexpr std::size_t kVideoPacketLowBytes = 4 * kMiB;

    constexpr std::size_t kAudioPacketHighBytes = 2 * kMiB;
    constexpr std::size_t kAudioPacketLowBytes = 1 * kMiB;

    constexpr std::size_t kGlobalPacketHighBytes = 16 * kMiB;
    constexpr std::size_t kGlobalPacketLowBytes = 8 * kMiB;

    constexpr std::size_t kAudioPcmMaxItems = 100;

    constexpr std::size_t kAudioPcmHighBytes = 4 * kMiB;
    constexpr std::size_t kAudioPcmLowBytes = 2 * kMiB;

    constexpr double kAudioPcmHighDurationSeconds = 2.0;
    constexpr double kAudioPcmLowDurationSeconds = 1.0;

    constexpr std::size_t kVideoFrameMaxItems = 12;

    constexpr std::size_t kVideoFrameHighBytes =32 * kMiB;
    constexpr std::size_t kVideoFrameLowBytes =16 * kMiB;
}


MediaPipeline::MediaPipeline(std::unique_ptr<AudioOutput> audio_output,std::unique_ptr<VideoOutput> video_output)
    : video_packet_queue_(
        kVideoPacketMaxItems,
        kVideoPacketHighBytes,
        kVideoPacketLowBytes),
      audio_packet_queue_(
        kAudioPacketMaxItems,
        kAudioPacketHighBytes,
        kAudioPacketLowBytes),
      dispatcher_(
        &video_packet_queue_,
        &audio_packet_queue_,
        kGlobalPacketHighBytes,
        kGlobalPacketLowBytes),
      audio_queue_(
        kAudioPcmMaxItems,
        kAudioPcmHighBytes,
        kAudioPcmLowBytes,
        kAudioPcmHighDurationSeconds,
        kAudioPcmLowDurationSeconds),
      audio_output_(std::move(audio_output)),
      frame_queue_(
        kVideoFrameMaxItems,
        kVideoFrameHighBytes,
        kVideoFrameLowBytes),
      video_output_(std::move(video_output))
{
}

MediaPipeline::MediaPipeline()
    : MediaPipeline(
          std::make_unique<SdlAudioOutput>(),
          std::make_unique<SdlVideoOutput>())
{
}

MediaPipeline::~MediaPipeline()
{
    if(has_joinable_threads())
    {
        request_cancel();
        join_threads();
    }
}

bool MediaPipeline::open(const std::string& filename)
{
    if(!transition_state(PlayerState::Idle, PlayerState::Opening))
    {
        LOG_ERROR("open() called in invalid state");
        return false;
    }

    LOG_INFO("MediaPipeline open");

    if(!reader_.open(filename))
    {
        transition_state(PlayerState::Opening, PlayerState::Error);
        return false;
    }

    const int video_stream_index = reader_.get_video_stream_index();
    const int audio_stream_index = reader_.get_audio_stream_index();

    has_video_ = video_stream_index >= 0;
    has_audio_ = audio_stream_index >= 0;

    video_time_base_ = reader_.get_video_time_base();
    audio_time_base_ = reader_.get_audio_time_base();

    dispatcher_.set_stream_index(video_stream_index, audio_stream_index);

    reader_.set_packet_sink(&dispatcher_);

    return transition_state(PlayerState::Opening,PlayerState::Opened);
}

bool MediaPipeline::prepare_decoder()
{
    if(!transition_state(PlayerState::Opened,PlayerState::Preparing))
    {
        LOG_ERROR("prepare_decoder() called in invalid state");
        return false;
    }

    if(has_video_ &&
       video_decoder_.open(reader_.get_video_codec_parameters()) !=
           DecoderStatus::Ok)
    {
        transition_state(PlayerState::Preparing, PlayerState::Error);
        return false;
    }

    if(has_audio_ &&
       audio_decoder_.open(reader_.get_audio_codec_parameters()) !=
           DecoderStatus::Ok)
    {
        transition_state(PlayerState::Preparing, PlayerState::Error);
        return false;
    }

    if(!has_video_ && !has_audio_)
    {
        LOG_ERROR("Media contains neither a supported video nor audio stream");
        transition_state(PlayerState::Preparing, PlayerState::Error);
        return false;
    }

    return transition_state(PlayerState::Preparing,PlayerState::Ready);
}

bool MediaPipeline::start()
{

    if(!transition_state(PlayerState::Ready, PlayerState::Playing))
    {
        LOG_ERROR("start() called in invalid state");
        return false;
    }

    LOG_INFO("Pipeline start");

    running_.store(true);

    demuxEof_.store(false);

    reset_exit_state();

    video_dropped_frames_.store(0, std::memory_order_relaxed);
    video_peak_consecutive_drops_.store(0, std::memory_order_relaxed);
    video_total_wait_seconds_.store(0.0, std::memory_order_relaxed);
    video_worst_late_seconds_.store(0.0, std::memory_order_relaxed);
    max_join_seconds_.store(0.0, std::memory_order_relaxed);

    // Exit aggregation expects one result for every worker kind. A worker for
    // a stream that does not exist is intentionally absent, so record it as a
    // completed no-op before starting the active workers.
    if(!has_video_)
    {
        record_worker_exit(WorkerKind::VideoDecode, WorkerExitReason::Completed);
        record_worker_exit(WorkerKind::VideoRender, WorkerExitReason::Completed);
    }

    if(!has_audio_)
    {
        record_worker_exit(WorkerKind::AudioDecode, WorkerExitReason::Completed);
        record_worker_exit(WorkerKind::AudioRender, WorkerExitReason::Completed);
    }

    demux_thread_ = std::thread([this]()
        {
            const WorkerExitReason reason = demux_worker();
            record_worker_exit(WorkerKind::Demux, reason);
        });

    if(has_video_)
    {
        video_decode_thread_ = std::thread([this]()
            {
                const WorkerExitReason reason = video_decode_worker();
                record_worker_exit(WorkerKind::VideoDecode, reason);
            });
    }

    if(has_audio_)
    {
        audio_decode_thread_ = std::thread([this]()
            {
                const WorkerExitReason reason = audio_decode_worker();
                record_worker_exit(WorkerKind::AudioDecode, reason);
            });
    }

    if(has_audio_)
    {
        audio_consumer_thread_ = std::thread([this]()
            {
                const WorkerExitReason reason = audio_render_worker();
                record_worker_exit(WorkerKind::AudioRender, reason);
            });
    }

    if(has_video_)
    {
        video_consumer_thread_ = std::thread([this]()
            {
                const WorkerExitReason reason = video_render_worker();
                record_worker_exit(WorkerKind::VideoRender, reason);
            });
    }

    return true;
}

WorkerExitReason MediaPipeline::demux_worker()
{
    while(running_)
    {
        if(!handle_pending_seek())
        {
            LOG_INFO("Demux thread finished");
            return WorkerExitReason::Error;
        }

        const PacketReadResult result = reader_.read_one_packet();

        if(result == PacketReadResult::Packet)
        {
            continue;
        }

        if(result == PacketReadResult::Stopped)
        {
            LOG_INFO("Demux stopped");

            video_packet_queue_.cancel();
            audio_packet_queue_.cancel();

            LOG_INFO("Demux thread finished");

            return WorkerExitReason::Cancelled;
        }

        if(result == PacketReadResult::Error)
        {
            report_error("Demux","Demux failed");

            LOG_INFO("Demux thread finished");

            return WorkerExitReason::Error;
        }

        /*
         * EOF 到达时，先再次确认有没有刚刚提交的 seek。
         *
         * 因为用户可能正好在 Demux 读到 EOF 附近发起 seek。
         */
        if(result == PacketReadResult::Eof)
        {
            demuxEof_.store(true);

            LOG_INFO("Demux reached EOF; waiting for buffered data or seek");

            /*
            * 注意：
            *
            * av_read_frame() 到 EOF，
            * 不代表用户已经播放到了最后一帧。
            *
            * PacketQueue / FrameQueue / AudioQueue
            * 中可能还缓存着一段尚未播放的数据。
            *
            * 所以这里不能马上 finish + 退出 Demux。
            *
            * 在缓存真正消耗完之前，
            * Demux 仍然保留接收 seek 的能力。
            */
            while(running_.load())
            {
                bool has_pending_seek = false;

                {
                    std::lock_guard<std::mutex> lock(seek_mutex_);

                    has_pending_seek = pending_seek_seconds_.has_value();
                }

                /*
                * EOF 等待期间用户又发起了 seek。
                * 回到 demux_worker() 主循环顶部，
                * 由 handle_pending_seek() 正式处理。
                */
                if(has_pending_seek)
                {
                    LOG_INFO("Seek requested while Demux is at EOF");

                    demuxEof_.store(false);

                    break;
                }

                //判断当前时间线还有没有已经读取/解码、但尚未消费完的数据。
                const bool has_buffered_data =
                    !video_packet_queue_.empty() ||
                    !audio_packet_queue_.empty() ||
                    !frame_queue_.empty() ||
                    !audio_queue_.empty();

                if(!has_buffered_data)
                {
                    //队列已经都空了。再检查一次 pending seek，尽量避免在即将 finish 时漏掉 seek。
                    {
                        std::lock_guard<std::mutex> lock(seek_mutex_);

                        if(pending_seek_seconds_.has_value())
                        {
                            demuxEof_.store(false);
                            break;
                        }
                    }

                    LOG_INFO("Buffered media data drained after EOF");

                    log_cache_metrics("EOF drained");

                    /*
                    * 到这里才真正告诉 Decoder：
                    * 当前输入彻底结束，可以执行 EOF flush。
                    */
                    video_packet_queue_.finish();
                    audio_packet_queue_.finish();

                    LOG_INFO("Demux thread finished");

                    return WorkerExitReason::Completed;
                }

                //不要在 EOF 状态下空转占满一个 CPU 核心。
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }

            if(!running_.load())
            {
                LOG_INFO("Demux stopped while waiting at EOF");

                return WorkerExitReason::Cancelled;
            }

            /*
            * 是 seek 把我们唤回来的。
            *
            * continue 后：
            *
            * while(running_)
            *      ↓
            * handle_pending_seek()
            *      ↓
            * avformat_seek_file()
            *      ↓
            * generation++
            *      ↓
            * 重新 av_read_frame()
            */
            continue;
        }
    }

    return WorkerExitReason::Cancelled;
}

WorkerExitReason MediaPipeline::video_decode_worker()
{
    LOG_INFO("videoDecode thread started");

    bool callback_failed = false;
    bool callback_cancelled = false;

    std::uint64_t decoding_generation = 0;

    auto on_video_frame = [&](AVFramePtr frame)
        {
            if(decoding_generation != seek_generation_.load())
            {
                return;
            }

            if(decoding_generation > 0 &&
            frame &&
            frame->pts != AV_NOPTS_VALUE &&
            video_time_base_.num != 0 &&
            video_time_base_.den != 0)
            {
                const double frame_seconds =timestamp_to_seconds(frame->pts,video_time_base_);

                const double target_seconds = seek_target_seconds_.load();

                if(frame_seconds < target_seconds)
                {
                    return;
                }
            }

            const QueuePushResult result = frame_queue_.push(std::move(frame),decoding_generation);

            if(result == QueuePushResult::Cancelled)
            {
                callback_cancelled = true;
                return;
            }

            if(result != QueuePushResult::Pushed)
            {
                callback_failed = true;
            }
        };

    std::uint64_t current_generation = 0;
    bool generation_initialized = false;

    while(true)
    {
        AVPacketPtr packet;
        std::uint64_t packet_generation = 0;

        const QueuePopResult pop_result = video_packet_queue_.pop(packet,packet_generation);

        if(pop_result == QueuePopResult::Cancelled)
        {
            frame_queue_.cancel();
            return WorkerExitReason::Cancelled;
        }

        if(pop_result == QueuePopResult::Drained)
        {
            break;
        }

        if(!packet)
        {
            report_error(
                "VideoDecoder",
                "VideoPacketQueue returned null packet");

            frame_queue_.cancel();
            return WorkerExitReason::Error;
        }

        if(!generation_initialized)
        {
            current_generation = packet_generation;
            generation_initialized = true;
        }
        else if(packet_generation != current_generation)
        {
            if(!video_decoder_.reset())
            {
                report_error("VideoDecoder","VideoDecoder reset failed after seek");

                frame_queue_.cancel();

                return WorkerExitReason::Error;
            }

            current_generation = packet_generation;

            LOG_INFO(
                "VideoDecoder switched to generation " +
                std::to_string(current_generation));
        }

        callback_failed = false;
        callback_cancelled = false;

        decoding_generation = packet_generation;

        const DecodeResult result = video_decoder_.decode(*packet, on_video_frame);

        if(callback_cancelled)
        {
            frame_queue_.cancel();

            return WorkerExitReason::Cancelled;
        }

        if(callback_failed)
        {
            report_error("VideoDecoder", "FrameQueue push failed");

            frame_queue_.cancel();

            return WorkerExitReason::Error;
        }

        if(result == DecodeResult::Error)
        {
            report_error("VideoDecoder", "VideoDecoder decode failed");

            frame_queue_.cancel();

            return WorkerExitReason::Error;
        }
    }

    if(demuxEof_.load())
    {
        callback_failed = false;
        callback_cancelled = false;

        if(!video_decoder_.flush(on_video_frame))
        {
            report_error("VideoDecoder", "VideoDecoder flush failed");

            frame_queue_.cancel();

            return WorkerExitReason::Error;
        }

        if(callback_cancelled)
        {
            frame_queue_.cancel();
            return WorkerExitReason::Cancelled;
        }

        if(callback_failed)
        {
            report_error("VideoDecoder", "FrameQueue push failed during flush");

            frame_queue_.cancel();

            return WorkerExitReason::Error;
        }
    }

    frame_queue_.finish();

    LOG_INFO("videoDecode thread finished");

    return WorkerExitReason::Completed;
}

WorkerExitReason MediaPipeline::audio_decode_worker()
{
    LOG_INFO("audioDecode thread started");

    bool callback_failed = false;
    bool callback_cancelled = false;

    std::uint64_t current_generation = 0;
    std::uint64_t decoding_generation = 0;
    bool generation_initialized = false;

    WorkerExitReason exit_reason = WorkerExitReason::Completed;

    auto on_audio_frame = [&](AVFramePtr frame)
        {
            if(decoding_generation != seek_generation_.load())
            {
                return;
            }
            if(!frame)
            {
                callback_failed = true;
                return;
            }

            if(decoding_generation > 0 &&
            frame->pts != AV_NOPTS_VALUE &&
            audio_time_base_.num != 0 &&
            audio_time_base_.den != 0)
            {
                const double frame_seconds = timestamp_to_seconds(frame->pts,audio_time_base_);

                const double target_seconds = seek_target_seconds_.load();

                if(frame_seconds < target_seconds)
                {
                    return;
                }
            }

            if(!audio_resampler_.initialized())
            {
                if(!audio_resampler_.init(*frame))
                {
                    LOG_ERROR("AudioResampler init failed");
                    callback_failed = true;
                    return;
                }
            }

            auto buffer = audio_resampler_.convert(*frame);

            if(!buffer)
            {
                LOG_ERROR("Audio resample failed");
                callback_failed = true;
                return;
            }

            buffer->generation = decoding_generation;

            const QueuePushResult push_result = audio_queue_.push(std::move(buffer));

            if(push_result == QueuePushResult::Cancelled)
            {
                callback_cancelled = true;
                return;
            }

            if(push_result != QueuePushResult::Pushed)
            {
                LOG_ERROR("AudioQueue push failed");
                callback_failed = true;
            }
        };

    bool should_flush = false;



    while(true)
    {
        AVPacketPtr packet;
        std::uint64_t packet_generation = 0;

        const QueuePopResult pop_result =audio_packet_queue_.pop(packet,packet_generation);

        if(pop_result == QueuePopResult::Cancelled)
        {
            exit_reason = WorkerExitReason::Cancelled;
            break;
        }

        if(pop_result == QueuePopResult::Drained)
        {
            should_flush = demuxEof_.load();
            break;
        }

        if(!packet)
        {
            report_error(
                "AudioDecoder",
                "AudioPacketQueue returned null packet");

            frame_queue_.cancel();
            return WorkerExitReason::Error;
        }

        if(!generation_initialized)
        {
            current_generation = packet_generation;
            generation_initialized = true;
        }
        else if(packet_generation != current_generation)
        {
            if(!audio_decoder_.reset())
            {
                report_error("AudioDecoder","AudioDecoder reset failed after seek");

                audio_queue_.cancel();

                return WorkerExitReason::Error;
            }

            audio_resampler_.reset();

            current_generation = packet_generation;

            LOG_INFO(
                "AudioDecoder switched to generation " +
                std::to_string(current_generation));
        }

        callback_failed = false;
        callback_cancelled = false;

        decoding_generation = packet_generation;

        const DecodeResult result = audio_decoder_.decode(*packet, on_audio_frame);

        if(callback_cancelled)
        {
            return WorkerExitReason::Cancelled;
        }

        if(callback_failed)
        {
            report_error("AudioDecode","Audio decode/resample callback failed");

            return WorkerExitReason::Error;
        }

        if(result == DecodeResult::Error)
        {
            report_error("AudioDecode","AudioDecoder decode failed");

            exit_reason = WorkerExitReason::Error;

            break;
        }
    }

    if(should_flush && exit_reason == WorkerExitReason::Completed)
    {
        LOG_INFO("Flushing audio decoder");

        if(!audio_decoder_.flush(on_audio_frame))
        {
            report_error("AudioDecode","AudioDecoder flush failed");

            exit_reason = WorkerExitReason::Error;
        }

        if(audio_resampler_.initialized() && exit_reason == WorkerExitReason::Completed)
        {
            LOG_INFO("Flushing audio resampler");

            while(running_)
            {
                std::unique_ptr<AudioBuffer> buffer;

                const ResamplerFlushResult result = audio_resampler_.flush(buffer);

                if(result == ResamplerFlushResult::BufferReady)
                {
                    buffer->generation = current_generation;

                    const QueuePushResult push_result = audio_queue_.push(std::move(buffer));

                    if(push_result != QueuePushResult::Pushed)
                    {
                        if(running_)
                        {
                            report_error("AudioDecoder", "Failed to push flushed PCM buffer");

                            exit_reason = WorkerExitReason::Error;
                        }
                        break;
                    }
                    continue;
                }

                if(result == ResamplerFlushResult::Drained)
                {
                    break;
                }

                report_error("AudioDecode","AudioResampler flush failed");

                exit_reason = WorkerExitReason::Error;

                break;
            }
        }
    }

    if(exit_reason != WorkerExitReason::Completed)
    {
        audio_queue_.cancel();
    }
    else
    {
        audio_queue_.finish();
    }

    LOG_INFO("AudioDecode thread finished");

    return exit_reason;
}

WorkerExitReason MediaPipeline::audio_render_worker()
{
    LOG_INFO("audioRender thread started");

    bool output_opened = false;
    bool drained = false;

    WorkerExitReason exit_reason = WorkerExitReason::Completed;

    std::uint64_t current_generation = 0;
    bool generation_initialized = false;

    while(true)
    {
        std::unique_ptr<AudioBuffer> buffer;

        const QueuePopResult pop_result = audio_queue_.pop(buffer);

        if(pop_result == QueuePopResult::Cancelled)
        {
            exit_reason = WorkerExitReason::Cancelled;
            break;
        }

        if(pop_result == QueuePopResult::Drained)
        {
            drained = true;
            break;
        }

        /*
        * 只有 QueuePopResult::Item 时，
        * buffer 才应该是有效对象。
        */
        if(!buffer)
        {
            report_error(
                "AudioRender",
                "AudioQueue returned null buffer");

            exit_reason = WorkerExitReason::Error;
            break;
        }

        if(buffer->generation != seek_generation_.load())
        {
            continue;
        }

        if(!generation_initialized)
        {
            current_generation = buffer->generation;
            generation_initialized = true;
        }
        else if(buffer->generation != current_generation)
        {
            current_generation = buffer->generation;

            audio_output_->reset_for_seek();

            audio_clock_.invalidate();

            LOG_INFO(
                "AudioRender switched to generation " +
                std::to_string(current_generation));
        }

        if(!running_)
        {
            exit_reason = WorkerExitReason::Cancelled;
            break;
        }

        if(!wait_if_paused())
        {
            exit_reason = WorkerExitReason::Cancelled;
            break;
        }

        if(!output_opened)
        {
            if(!audio_output_->open(buffer->sample_rate,buffer->channels))
            {
                report_error("AudioRender", "AudioOutput open failed");

                exit_reason = WorkerExitReason::Error;

                break;
            }

            output_opened = true;
        }

        if(!audio_output_->write(*buffer))
        {
            if(running_)
            {
                report_error("AudioRender", "AudioOutput write failed");

                exit_reason = WorkerExitReason::Error;
            }
            else
            {
                exit_reason = WorkerExitReason::Cancelled;
            }

            break;
        }
        const double device_clock_seconds = audio_output_->clock_seconds();

        if(!audio_clock_.valid())
        {
            audio_clock_.start(device_clock_seconds);
        }
        else
        {
            audio_clock_.reset(device_clock_seconds);
        }
    }

    const bool should_drain = exit_reason == WorkerExitReason::Completed &&
                                drained && demuxEof_.load() && running_.load();

    audio_output_->close(should_drain ? AudioCloseMode::Drain : AudioCloseMode::Discard);

    LOG_INFO("audioRender thread finished");

    return exit_reason;
}

WorkerExitReason MediaPipeline::video_render_worker()
{
    LOG_INFO("videoRender thread started");

    bool output_opened = false;

    bool video_clock_initialized = false;

    double first_video_pts_seconds = 0.0;

    constexpr auto kSyncWaitStep = std::chrono::milliseconds(5);

    double last_video_clock_seconds = 0.0;
    bool last_video_clock_valid = false;

    constexpr double kMaxReasonableJumpSeconds = 1.0;
    constexpr std::size_t kMaxConsecutiveDrops = 5;

    std::size_t dropped_frames = 0;  //总共丢了多少显示帧
    std::size_t consecutive_drops = 0;  //当前已经连续丢了多少帧
    std::size_t peak_consecutive_drops = 0;  //整次播放出现过的最大连续丢帧数

    double total_wait_seconds = 0.0;   //因视频早到累计等待多久
    double worst_late_seconds = 0.0;   //   出现过的最大视频落后量

    WorkerExitReason exit_reason = WorkerExitReason::Completed;

    std::uint64_t current_generation = 0;
    bool generation_initialized = false;

    while(true)
    {
        AVFramePtr frame;
        std::uint64_t frame_generation = 0;

        const QueuePopResult pop_result =frame_queue_.pop(frame,frame_generation);

        bool drop_frame = false;

        bool skip_sync = false;

        if(pop_result == QueuePopResult::Cancelled)
        {
            exit_reason = WorkerExitReason::Cancelled;
            break;
        }

        if(pop_result == QueuePopResult::Drained)
        {
            break;
        }

        if(!frame)
        {
            report_error("VideoRender","FrameQueue returned null frame");

            exit_reason = WorkerExitReason::Error;
            break;
        }

        if(frame_generation != seek_generation_.load())
        {
            continue;
        }

        if(!running_)
        {
            exit_reason = WorkerExitReason::Cancelled;
            break;
        }

        if(!wait_if_paused())
        {
            exit_reason = WorkerExitReason::Cancelled;
            break;
        }

        if(!generation_initialized)
        {
            current_generation = frame_generation;
            generation_initialized = true;
        }
        else if(frame_generation != current_generation)
        {
            current_generation = frame_generation;

            video_clock_initialized = false;
            first_video_pts_seconds = 0.0;

            last_video_clock_valid = false;
            last_video_clock_seconds = 0.0;

            LOG_INFO(
                "VideoRender switched to generation " +
                std::to_string(current_generation));
        }

        if(!output_opened)
        {
            if(!video_output_->open(frame->width,frame->height))
            {
                report_error("VideoRender", "VideoOutput open failed");

                exit_reason = WorkerExitReason::Error;

                break;
            }

            output_opened = true;
        }

        if(frame->pts != AV_NOPTS_VALUE && video_time_base_.num != 0 && video_time_base_.den != 0)
        {
            const double pts_seconds = timestamp_to_seconds(frame->pts, video_time_base_);

            if(!video_clock_initialized)
            {
                first_video_pts_seconds = pts_seconds;

                video_clock_initialized = true;

                LOG_INFO(
                    "Video clock initialized: firstPts=" +
                    std::to_string(frame->pts) +
                    ", firstPtsSeconds=" +
                    std::to_string(
                        first_video_pts_seconds) +
                    ", timeBase=" +
                    std::to_string(video_time_base_.num) +
                    "/" +
                    std::to_string(video_time_base_.den)
                );
            }

            const double video_clock_seconds = pts_seconds - first_video_pts_seconds;

            if(last_video_clock_valid)
            {
                const double jump_seconds = video_clock_seconds - last_video_clock_seconds;

                if(std::abs(jump_seconds) > kMaxReasonableJumpSeconds)
                {
                    LOG_WARN(
                        "Video timestamp jump detected: jump=" +
                        std::to_string(jump_seconds));

                    skip_sync = true;
                }
            }

            last_video_clock_seconds = video_clock_seconds;
            last_video_clock_valid = true;

            if(!skip_sync && audio_clock_.valid())
            {
                while(running_)
                {
                    if(!wait_if_paused())
                    {
                        break;
                    }

                    const double audio_clock_seconds = audio_clock_.seconds();

                    const VideoSyncDecision decision = decide_video_sync(
                        video_clock_seconds,
                        audio_clock_seconds,
                        0.030,
                        0.100);

                    if(decision.diff_seconds < worst_late_seconds)
                    {
                        worst_late_seconds = decision.diff_seconds;
                    }

                    if(decision.action == VideoSyncAction::Render)
                    {
                        break;
                    }

                    const VideoSyncAction limited_action = apply_video_drop_limit(
                            decision.action,
                            consecutive_drops,
                            kMaxConsecutiveDrops);

                    if(limited_action == VideoSyncAction::Render)
                    {
                        if(decision.action == VideoSyncAction::Drop)
                        {
                            LOG_WARN(
                                "Video drop limit reached; rendering late frame: diff=" +
                                std::to_string(decision.diff_seconds) +
                                "s");
                        }

                        break;
                    }

                    if(limited_action == VideoSyncAction::Drop)
                    {
                        ++consecutive_drops;
                        ++dropped_frames;

                        if(consecutive_drops > peak_consecutive_drops)
                        {
                            peak_consecutive_drops = consecutive_drops;
                        }

                        LOG_WARN(
                            "Video frame dropped: diff=" +
                            std::to_string(decision.diff_seconds) +
                            "s, consecutive=" +
                            std::to_string(consecutive_drops) +
                            ", total=" +
                            std::to_string(dropped_frames));

                        drop_frame = true;

                        break;
                    }

                    /*
                    * VideoSync 给出的 wait_seconds 可能小于固定的 5ms。
                    *
                    * 因此每次最多等待 5ms，但在已经非常接近目标时，
                    * 只等待剩余建议时间，避免人为等待过头。
                    */
                    const double max_wait_step_seconds =
                        std::chrono::duration<double>(kSyncWaitStep).count();

                    const double wait_seconds =
                        decision.wait_seconds < max_wait_step_seconds
                            ? decision.wait_seconds
                            : max_wait_step_seconds;

                    if(wait_seconds > 0.0)
                    {
                        const auto wait_start =
                            std::chrono::steady_clock::now();

                        std::this_thread::sleep_for(
                            std::chrono::duration<double>(wait_seconds));

                        const auto wait_end =
                            std::chrono::steady_clock::now();

                        total_wait_seconds +=
                            std::chrono::duration<double>(
                                wait_end - wait_start)
                                .count();
                    }
                }

                if(!running_)
                {
                    exit_reason = WorkerExitReason::Cancelled;

                    break;
                }
            }
        }
        else if(frame->pts == AV_NOPTS_VALUE)
        {
            LOG_WARN("Video frame has no valid PTS; ""rendering without A/V sync");
        }

        if(!wait_if_paused())
        {
            exit_reason = WorkerExitReason::Cancelled;
            break;
        }

        if(drop_frame)
        {
            continue;
        }

        /*
        * 一旦真正显示了一帧，
        * 当前这一轮连续丢帧序列就结束了。
        */
        consecutive_drops = 0;

        if(!video_output_->render(*frame))
        {
            report_error("VideoRender", "VideoOutput render failed");

            exit_reason = WorkerExitReason::Error;

            break;
        }
    }

    LOG_INFO(
        "Video sync metrics: dropped=" +
        std::to_string(dropped_frames) +
        ", peakConsecutiveDrops=" +
        std::to_string(peak_consecutive_drops) +
        ", totalWait=" +
        std::to_string(total_wait_seconds) +
        "s, worstLate=" +
        std::to_string(-worst_late_seconds) +
        "s");

    video_dropped_frames_.store(
        dropped_frames,
        std::memory_order_relaxed);
    video_peak_consecutive_drops_.store(
        peak_consecutive_drops,
        std::memory_order_relaxed);
    video_total_wait_seconds_.store(
        total_wait_seconds,
        std::memory_order_relaxed);
    video_worst_late_seconds_.store(
        -worst_late_seconds,
        std::memory_order_relaxed);

    video_output_->close();

    LOG_INFO("videoRender thread finished");

    return exit_reason;
}

bool MediaPipeline::wait()
{
    {
        std::lock_guard<std::mutex> lock(state_mutex_);

        if(state_ != PlayerState::Playing)
        {
            LOG_ERROR(
                std::string("wait() called in invalid state: ") +
                player_state_name(state_));
            return false;
        }
    }

    join_threads();

    running_.store(false);

    const PipelineExitReason reason = aggregate_exit_reason();

    set_final_exit_reason(reason);

    const std::string final_error_message = error_message();

    {
        std::lock_guard<std::mutex> lock(state_mutex_);

        if(state_ == PlayerState::Stopping || state_ == PlayerState::Stopped)
        {
            return true;
        }

        if(state_ != PlayerState::Playing)
        {
            LOG_ERROR(
                std::string("wait() finished in unexpected state: ") +
                player_state_name(state_));

            return false;
        }

        if(reason == PipelineExitReason::Completed)
        {
            LOG_INFO("Player state: Playing -> Completed");

            state_ = PlayerState::Completed;

            return true;
        }

        if(reason == PipelineExitReason::Error)
        {
            LOG_ERROR(
                std::string("Player state: Playing -> Error: ") +
                final_error_message);

            state_ = PlayerState::Error;

            return false;
        }

        LOG_ERROR("Pipeline finished with unexpected exit reason");

        state_ = PlayerState::Error;

        return false;
    }
}

bool MediaPipeline::stop()
{
    {
        std::lock_guard<std::mutex> lock(state_mutex_);

        if(state_ == PlayerState::Stopped)
        {
            return true;
        }
    }

    if(!transition_to_stopping())
    {
        return false;
    }

    LOG_INFO("Pipeline stop");

    {
        std::lock_guard<std::mutex> lock(exit_mutex_);

        if(exit_reason_ == PipelineExitReason::None)
        {
            exit_reason_ = PipelineExitReason::Stopped;
        }
    }

    request_cancel();

    join_threads();

    const PipelineExitReason reason = aggregate_exit_reason();

    set_final_exit_reason(reason);

    if(reason == PipelineExitReason::Error)
    {
        if(!transition_state(PlayerState::Stopping, PlayerState::Error))
        {
            LOG_ERROR("Failed to transition from Stopping to Error");
        }

        return false;
    }

    if(!transition_state(PlayerState::Stopping, PlayerState::Stopped))
    {
        LOG_ERROR("Failed to transition from Stopping to Stopped");
        return false;
    }

    return true;
}

bool MediaPipeline::has_joinable_threads() const
{
    return demux_thread_.joinable() ||
           video_decode_thread_.joinable() ||
           audio_decode_thread_.joinable() ||
           audio_consumer_thread_.joinable() ||
           video_consumer_thread_.joinable();
}

void MediaPipeline::request_cancel()
{
    running_.store(false);

    pause_cv_.notify_all();

    audio_output_->request_stop();

    dispatcher_.request_stop();
    reader_.request_stop();

    video_packet_queue_.cancel();
    audio_packet_queue_.cancel();
    frame_queue_.cancel();
    audio_queue_.cancel();

    log_cache_metrics("after cancel");
}

void MediaPipeline::join_threads()
{
    const auto join_start = std::chrono::steady_clock::now();

    std::lock_guard<std::mutex>lock(join_mutex_);

    if(demux_thread_.joinable())
    {
        demux_thread_.join();
    }

    if(video_decode_thread_.joinable())
    {
        video_decode_thread_.join();
    }

    if(audio_decode_thread_.joinable())
    {
        audio_decode_thread_.join();
    }

    if(audio_consumer_thread_.joinable())
    {
        audio_consumer_thread_.join();
    }

    if(video_consumer_thread_.joinable())
    {
        video_consumer_thread_.join();
    }

    const double elapsed_seconds =
        std::chrono::duration<double>(
            std::chrono::steady_clock::now() - join_start)
            .count();

    double previous_max =
        max_join_seconds_.load(std::memory_order_relaxed);

    while(previous_max < elapsed_seconds &&
          !max_join_seconds_.compare_exchange_weak(
              previous_max,
              elapsed_seconds,
              std::memory_order_relaxed))
    {
    }
}


double MediaPipeline::audio_clock_seconds() const
{
    if(!audio_clock_.valid())
    {
        return 0.0;
    }

    return audio_clock_.seconds();
}

PlayerState MediaPipeline::state() const
{
    std::lock_guard<std::mutex>lock(state_mutex_);
    return state_;
}

bool MediaPipeline::transition_state(PlayerState expected, PlayerState next)
{
    std::lock_guard<std::mutex> lock(state_mutex_);

    if(state_ != expected)
    {
        LOG_ERROR(
            std::string("Invalid state transition: expected ") +
            player_state_name(expected) +
            ", actual " +
            player_state_name(state_) +
            ", next " +
            player_state_name(next));

        return false;
    }

    if(!is_valid_transition(state_, next))
    {
        LOG_ERROR(
            std::string("Illegal player state transition: ") +
            player_state_name(state_) +
            " -> " +
            player_state_name(next));

        return false;
    }

    LOG_INFO(
        std::string("Player state: ") +
        player_state_name(state_) +
        " -> " +
        player_state_name(next));

    state_ = next;

    return true;
}

bool MediaPipeline::is_valid_transition(PlayerState from, PlayerState to)
{
    switch(from)
    {
    case PlayerState::Idle:
        return to == PlayerState::Opening;

    case PlayerState::Opening:
        return to == PlayerState::Opened ||
               to == PlayerState::Error;

    case PlayerState::Opened:
        return to == PlayerState::Preparing;

    case PlayerState::Preparing:
        return to == PlayerState::Ready ||
               to == PlayerState::Error;

    case PlayerState::Ready:
        return to == PlayerState::Playing;

    case PlayerState::Playing:
        return to == PlayerState::Paused ||
            to == PlayerState::Seeking ||
            to == PlayerState::Completed ||
            to == PlayerState::Stopping ||
            to == PlayerState::Error;

    case PlayerState::Paused:
        return to == PlayerState::Playing ||
            to == PlayerState::Seeking ||
            to == PlayerState::Stopping ||
            to == PlayerState::Error;

    case PlayerState::Seeking:
        return to == PlayerState::Playing ||
            to == PlayerState::Paused ||
            to == PlayerState::Stopping ||
            to == PlayerState::Error;

    case PlayerState::Stopping:
        return to == PlayerState::Stopped ||
               to == PlayerState::Error;

    case PlayerState::Stopped:
    case PlayerState::Completed:
    case PlayerState::Error:
        return false;
    }

    return false;
}

bool MediaPipeline::wait_if_paused()
{
    std::unique_lock<std::mutex> lock(state_mutex_);

    pause_cv_.wait(lock,[this]()
        {
            return
                (state_ != PlayerState::Paused &&
                 state_ != PlayerState::Seeking) ||
                !running_.load();
        });

    return running_.load();
}

bool MediaPipeline::transition_to_stopping()
{
    std::lock_guard<std::mutex> lock(state_mutex_);

    if(state_ != PlayerState::Playing && state_ != PlayerState::Paused && state_ != PlayerState::Seeking)
    {
        LOG_ERROR(
            std::string("stop() called in invalid state: ") +
            player_state_name(state_));

        return false;
    }

    if(!is_valid_transition(state_, PlayerState::Stopping))
    {
        LOG_ERROR(
            std::string("Illegal player state transition: ") +
            player_state_name(state_) +
            " -> Stopping");

        return false;
    }

    LOG_INFO(
        std::string("Player state: ") +
        player_state_name(state_) +
        " -> Stopping");

    state_ = PlayerState::Stopping;

    return true;
}

bool MediaPipeline::pause()
{
    if(!transition_state(PlayerState::Playing,PlayerState::Paused))
    {
        LOG_ERROR("pause() called in invalid state");
        return false;
    }

    audio_output_->pause();

    audio_clock_.pause();

    LOG_INFO("Pipeline paused");

    return true;
}

bool MediaPipeline::resume()
{
    if(!transition_state(PlayerState::Paused,PlayerState::Playing))
    {
        LOG_ERROR("resume() called in invalid state");
        return false;
    }

    audio_output_->resume();

    audio_clock_.resume();

    pause_cv_.notify_all();

    LOG_INFO("Pipeline resumed");

    return true;
}

void MediaPipeline::report_error(const std::string& source,const std::string& message)
{
    bool first_error = false;

    {
        std::lock_guard<std::mutex> lock(exit_mutex_);

        /*
         * 只保存第一个真正的错误。
         *
         * 后续线程通常会因为 request_cancel() 而跟着退出，
         * 那些 Cancelled 只是传播结果，不应该覆盖第一现场。
         */
        if(exit_reason_ == PipelineExitReason::None)
        {
            exit_reason_ = PipelineExitReason::Error;
            error_message_ = source + ": " + message;
            first_error = true;
        }
    }

    if(first_error)
    {
        LOG_ERROR(std::string("Pipeline error reported by ") + source + ": " + message);
    }

    request_cancel();
}

void MediaPipeline::record_worker_exit(WorkerKind worker,WorkerExitReason reason)
{
    std::lock_guard<std::mutex> lock(exit_mutex_);

    const auto index = static_cast<std::size_t>(worker);

    worker_exit_reasons_[index] = reason;
}

void MediaPipeline::reset_exit_state()
{
    std::lock_guard<std::mutex> lock(exit_mutex_);

    for(auto& reason : worker_exit_reasons_)
    {
        reason.reset();
    }

    exit_reason_ = PipelineExitReason::None;
    error_message_.clear();
}

PipelineExitReason MediaPipeline::aggregate_exit_reason() const
{
    std::lock_guard<std::mutex> lock(exit_mutex_);

    if(exit_reason_ == PipelineExitReason::Error)
    {
        return PipelineExitReason::Error;
    }

    if(exit_reason_ == PipelineExitReason::Stopped)
    {
        return PipelineExitReason::Stopped;
    }

    bool all_completed = true;

    for(const auto& reason : worker_exit_reasons_)
    {
        if(!reason.has_value())
        {
            all_completed = false;
            continue;
        }

        if(*reason == WorkerExitReason::Error)
        {
            return PipelineExitReason::Error;
        }

        if(*reason != WorkerExitReason::Completed)
        {
            all_completed = false;
        }
    }

    if(all_completed)
    {
        return PipelineExitReason::Completed;
    }

    /*
     * 没有 stop、没有已经记录的 Error，
     * 但线程却以 Cancelled / 未记录状态结束，
     * 对 Pipeline 来说属于异常终止。
     */
    return PipelineExitReason::Error;
}

PipelineExitReason MediaPipeline::exit_reason() const
{
    std::lock_guard<std::mutex> lock(exit_mutex_);
    return exit_reason_;
}

std::string MediaPipeline::error_message() const
{
    std::lock_guard<std::mutex> lock(exit_mutex_);
    return error_message_;
}

PipelineMetricsSnapshot MediaPipeline::metrics_snapshot() const
{
    PipelineMetricsSnapshot snapshot;

    // Each queue is internally consistent because its own mutex protects the
    // read. The four queues are sampled sequentially, so current values are a
    // diagnostic snapshot rather than a globally atomic transaction.
    snapshot.video_packets = video_packet_queue_.metrics();
    snapshot.audio_packets = audio_packet_queue_.metrics();
    snapshot.video_frames = frame_queue_.metrics();
    snapshot.audio_pcm = audio_queue_.metrics();

    snapshot.total_current_queue_bytes =
        snapshot.video_packets.current_bytes +
        snapshot.audio_packets.current_bytes +
        snapshot.video_frames.current_bytes +
        snapshot.audio_pcm.current_bytes;

    snapshot.sum_of_queue_peak_bytes =
        snapshot.video_packets.peak_bytes +
        snapshot.audio_packets.peak_bytes +
        snapshot.video_frames.peak_bytes +
        snapshot.audio_pcm.peak_bytes;

    snapshot.video_dropped_frames =
        video_dropped_frames_.load(std::memory_order_relaxed);
    snapshot.video_peak_consecutive_drops =
        video_peak_consecutive_drops_.load(std::memory_order_relaxed);
    snapshot.video_total_wait_seconds =
        video_total_wait_seconds_.load(std::memory_order_relaxed);
    snapshot.video_worst_late_seconds =
        video_worst_late_seconds_.load(std::memory_order_relaxed);
    snapshot.max_join_seconds =
        max_join_seconds_.load(std::memory_order_relaxed);

    return snapshot;
}

void MediaPipeline::set_final_exit_reason(PipelineExitReason reason)
{
    std::lock_guard<std::mutex> lock(exit_mutex_);

    if(exit_reason_ == PipelineExitReason::None)
    {
        exit_reason_ = reason;
    }
}

bool MediaPipeline::seek(double seconds)
{
    if(seconds < 0.0)
    {
        LOG_ERROR("seek() target must not be negative");
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        //第一次 seek： Playing -> Seeking   Paused  -> Seeking
        //同时记住 seek 完成后应该恢复到哪个状态。
        if(state_ == PlayerState::Playing || state_ == PlayerState::Paused)
        {
            seek_resume_state_ = state_;

            LOG_INFO(std::string("Player state: ") + player_state_name(state_) +" -> Seeking");

            state_ = PlayerState::Seeking;
        }
        //已经在 Seeking 时再次 seek：不重新修改 seek_resume_state_，只更新 pending target。
        //这样快速拖动进度条时，后提交的目标可以覆盖前一个尚未处理的目标。
        else if(state_ == PlayerState::Seeking)
        {
            LOG_INFO("Seek updated while another seek is pending");
        }
        else
        {
            LOG_ERROR(std::string("seek() called in invalid state: ") +player_state_name(state_));

            return false;
        }
    }

    {
        std::lock_guard<std::mutex> lock(seek_mutex_);
        pending_seek_seconds_ = seconds;
    }

    //Demux 可能正在 PacketDispatcher 的背压条件变量里等待。临时 interrupt 把它叫醒，让它返回 demux 控制循环处理 seek。
    dispatcher_.request_interrupt();

    LOG_INFO("Seek requested: target=" + std::to_string(seconds) + "s");

    return true;
}

void MediaPipeline::log_cache_metrics(const char* reason)
{
    const PipelineMetricsSnapshot snapshot = metrics_snapshot();

    LOG_INFO(
        std::string("Cache metrics [") +
        reason +
        "]: videoPacket=" +
        std::to_string(snapshot.video_packets.current_bytes) +
        "B, audioPacket=" +
        std::to_string(snapshot.audio_packets.current_bytes) +
        "B, videoFrame=" +
        std::to_string(snapshot.video_frames.current_bytes) +
        "B, audioPCM=" +
        std::to_string(snapshot.audio_pcm.current_bytes) +
        "B, audioDuration=" +
        std::to_string(snapshot.audio_pcm.current_duration_seconds) +
        "s, totalTracked=" +
        std::to_string(snapshot.total_current_queue_bytes) +
        "B, sumQueuePeaks=" +
        std::to_string(snapshot.sum_of_queue_peak_bytes) +
        "B");
}

void MediaPipeline::clear_pipeline_for_seek()
{
    log_cache_metrics("before seek clear");

    video_packet_queue_.clear();
    audio_packet_queue_.clear();

    frame_queue_.clear();
    audio_queue_.clear();

    log_cache_metrics("after seek clear");

    dispatcher_.clear_interrupt();

    demuxEof_.store(false);
}

bool MediaPipeline::handle_pending_seek()
{
    std::optional<double> seek_target;

    {
        std::lock_guard<std::mutex> lock(seek_mutex_);

        if(!pending_seek_seconds_.has_value())
        {
            return true;
        }

        seek_target = pending_seek_seconds_;
        pending_seek_seconds_.reset();
    }

    LOG_INFO("Handling seek in Demux thread: target=" + std::to_string(*seek_target) + "s");

    //AVFormatContext 仍然只由 Demux thread 操作。
    if(!reader_.seek_seconds(*seek_target))
    {
        report_error("Seek", "MediaReader seek failed");

        return false;
    }

    seek_target_seconds_.store(*seek_target);

    //新时间线开始。 之后由 generation 区分 seek 前后的数据。
    const std::uint64_t new_generation = seek_generation_.fetch_add(1) + 1;

    dispatcher_.set_generation(new_generation);

    audio_clock_.invalidate();

    LOG_INFO("Seek generation changed to " + std::to_string(new_generation));

    /*
     * 清掉仍然停留在各 Queue 中的旧时间线数据。
     *
     * 已经被 worker pop 出去的数据，
     * 后续由 generation 机制负责识别和丢弃。
     */
    clear_pipeline_for_seek();

    if(exit_reason() == PipelineExitReason::Error)
    {
        return false;
    }

    PlayerState resume_state = PlayerState::Playing;

    {
        std::lock_guard<std::mutex> lock(state_mutex_);

        /*
         * stop() 可能在 seek 执行过程中抢先把状态改成 Stopping。
         * 这种情况下不能再把它覆盖成 Playing / Paused。
         */
        if(state_ != PlayerState::Seeking)
        {
            return true;
        }

        resume_state = seek_resume_state_;

        LOG_INFO(std::string("Player state: Seeking -> ") + player_state_name(resume_state));

        state_ = resume_state;
    }

    /*
     * Playing 状态需要唤醒 Render worker。
     *
     * 如果恢复到 Paused，它们被唤醒后重新检查谓词，
     * 仍然会继续等待，不会开始播放。
     */
    pause_cv_.notify_all();

    return true;
}
