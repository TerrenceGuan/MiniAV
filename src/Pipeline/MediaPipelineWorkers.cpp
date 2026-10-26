#include "Pipeline/MediaPipeline.h"

#include "Common/Logger.h"
#include "Media/MediaUtils.h"
#include "Queue/QueueStatus.h"

#include <libavutil/frame.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

WorkerExitReason MediaPipeline::demux_worker()
{
    while(running_)
    {
        if(!handle_pending_seek())
        {
            LOG_INFO("Demux thread finished");
            return WorkerExitReason::Error;
        }

        AVPacketPtr packet;
        const PacketReadResult result = reader_.read_one_packet(packet);

        if(result == PacketReadResult::Packet)
        {
            dispatcher_.dispatch(std::move(packet));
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
            report_error("Demux", reader_.last_error_message());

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

        const bool generation_changed =
            !generation_initialized || buffer->generation != current_generation;

        if(generation_changed)
        {
            current_generation = buffer->generation;
            generation_initialized = true;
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

        if(generation_changed)
        {
            audio_output_->reset_for_seek(current_generation);

            LOG_INFO(
                "AudioRender switched to generation " +
                std::to_string(current_generation));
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

        const QueuePopResult pop_result = frame_queue_.pop(frame,frame_generation);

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

            video_clock_.invalidate();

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

                //----------test

                const AudioClockSnapshot audio_clock = current_audio_clock();
                const bool audio_valid = audio_clock.valid &&
                                         audio_clock.generation == frame_generation;

                LOG_INFO(
                    "Video generation first frame: generation=" +
                    std::to_string(frame_generation) +
                    ", pts=" + std::to_string(pts_seconds) +
                    ", audioClockValid=" + std::to_string(audio_valid) +
                    ", audioClock=" +
                    std::to_string(
                        audio_valid ? audio_clock.elapsed_seconds : 0.0
                    )
                );

                //---------test1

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

            AudioClockSnapshot audio_clock = current_audio_clock();

            if(!skip_sync && audio_clock.valid &&
               audio_clock.generation == frame_generation)
            {
                while(running_)
                {
                    // Seek 已切换 generation，
                    // 当前帧属于旧时间线，不允许继续等待。
                    if(frame_generation != seek_generation_.load())
                    {
                        drop_frame = true;
                        break;
                    }

                    if(!wait_if_paused())
                    {
                        break;
                    }

                    if(frame_generation != seek_generation_.load())
                    {
                        drop_frame = true;
                        break;
                    }

                    audio_clock = current_audio_clock();

                    if(!audio_clock.valid ||
                       audio_clock.generation != frame_generation)
                    {
                        break;
                    }

                    const VideoSyncDecision decision = decide_video_sync(
                        video_clock_seconds,
                        audio_clock.elapsed_seconds,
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

            else if(!has_audio_)
            {
                // 纯视频：使用独立 Video Clock 按 PTS 调度。
                // video_clock_seconds 由当前 generation 第一帧
                // 的 PTS 归一化得到。

                if(skip_sync)
                {
                    // 遇到明显不连续的 PTS，重建计时锚点，
                    // 避免持续等待异常时间戳。
                    if(frame_generation == seek_generation_.load())
                    {
                        std::lock_guard<std::mutex> state_lock(state_mutex_);

                        if(state_ == PlayerState::Playing)
                        {
                            video_clock_.reset(video_clock_seconds);
                        }
                    }
                }
                else
                {
                    while(running_.load() &&
                        frame_generation == seek_generation_.load())
                    {
                        if(!wait_if_paused())
                        {
                            break;
                        }

                        // 与 pause() 的状态转换协调：
                        // 只在 Playing 时启动新的计时锚点。
                        {
                            std::lock_guard<std::mutex> state_lock(
                                state_mutex_);

                            if(state_ == PlayerState::Playing &&
                            !video_clock_.valid())
                            {
                                video_clock_.start(video_clock_seconds);
                            }
                        }

                        if(!video_clock_.valid())
                        {
                            continue;
                        }

                        const double remaining_seconds =
                            video_clock_seconds - video_clock_.seconds();

                        if(remaining_seconds <= 0.0)
                        {
                            break;
                        }

                        const double max_step_seconds =
                            std::chrono::duration<double>(
                                kSyncWaitStep).count();

                        const double wait_seconds =
                            remaining_seconds < max_step_seconds
                                ? remaining_seconds
                                : max_step_seconds;

                        std::this_thread::sleep_for(
                            std::chrono::duration<double>(
                                wait_seconds));
                    }

                    if(!running_.load())
                    {
                        exit_reason = WorkerExitReason::Cancelled;
                        break;
                    }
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

        if(!running_.load())
        {
            exit_reason = WorkerExitReason::Cancelled;
            break;
        }

        /*
        * 一旦真正显示了一帧，
        * 当前这一轮连续丢帧序列就结束了。
        */
        consecutive_drops = 0;

        bool rendered = false;

        {
            // Seek 切代和最终检查、呈现使用同一把锁。若 Seek 先完成，
            // 旧帧会在锁内被拒绝；若呈现先完成，Seek 随后会清空旧画面。
            std::lock_guard<std::mutex> lock(seek_mutex_);

            if(frame_generation != seek_generation_.load())
            {
                continue;
            }

            rendered = video_output_->render(*frame);
        }

        if(!rendered)
        {
            report_error("VideoRender", "VideoOutput render failed");

            exit_reason = WorkerExitReason::Error;

            break;
        }

        // 只有纯视频需要使用视频呈现位置作为播放进度。
        // 带音频的媒体继续使用 Audio Clock。
        if(!has_audio_ &&
        frame->pts != AV_NOPTS_VALUE &&
        video_time_base_.num > 0 &&
        video_time_base_.den > 0)
        {
            const double pts_seconds = timestamp_to_seconds(frame->pts,video_time_base_);

            const double raw_position = pts_seconds - video_start_seconds_;

            if(std::isfinite(raw_position))
            {
                const double position = raw_position < 0.0 ? 0.0 : raw_position;

                std::lock_guard<std::mutex> lock(seek_mutex_);

                // 如果渲染过程中发生 Seek，
                // 旧 generation 的帧不能覆盖新进度。
                if(frame_generation == seek_generation_.load())
                {
                    video_position_seconds_.store(position,std::memory_order_relaxed);
                }
            }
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
