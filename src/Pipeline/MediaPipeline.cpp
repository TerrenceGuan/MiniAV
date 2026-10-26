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
#include <libavcodec/avcodec.h>

namespace
{
    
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
      video_decoder_("VideoDecoder"),
      audio_decoder_("AudioDecoder"),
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

void MediaPipeline::set_io_interrupt(std::shared_ptr<PlaybackIoInterrupt> interrupt)
{
    reader_.set_io_interrupt(std::move(interrupt));
}

bool MediaPipeline::start(const std::string& filename)
{
    if(state() != PlayerState::Idle)
    {
        LOG_ERROR("start() called in invalid state");
        return false;
    }

    reset_exit_state();
    LOG_INFO("MediaPipeline start");

    if(!reader_.open(filename))
    {
        if (reader_.cancelled())
            return false;
        return fail_start("failed to open media: " + filename +
                          "; " + reader_.last_error_message());
    }

    const int video_stream_index = reader_.get_video_stream_index();
    const int audio_stream_index = reader_.get_audio_stream_index();

    has_video_ = video_stream_index >= 0;
    has_audio_ = audio_stream_index >= 0;


    media_info_ = MediaInfo{};

    // 提取视频流信息
    if(has_video_)
    {
        const AVCodecParameters* params = reader_.get_video_codec_parameters();

        if(params != nullptr)
        {
            media_info_.has_video = true;

            media_info_.video_codec = avcodec_get_name(params->codec_id);

            media_info_.video_width = params->width;
            media_info_.video_height = params->height;
        }
    }

    // 提取音频流信息
    if(has_audio_)
    {
        const AVCodecParameters* params = reader_.get_audio_codec_parameters();

        if(params != nullptr)
        {
            media_info_.has_audio = true;

            media_info_.audio_codec = avcodec_get_name(params->codec_id);

            media_info_.audio_sample_rate = params->sample_rate;

            media_info_.audio_channels = params->ch_layout.nb_channels;
        }
    }


    video_time_base_ = reader_.get_video_time_base();
    audio_time_base_ = reader_.get_audio_time_base();

    video_start_seconds_ = reader_.video_start_seconds().value_or(0.0);
    video_position_seconds_.store(0.0, std::memory_order_relaxed);

    dispatcher_.set_stream_index(video_stream_index, audio_stream_index);

    if(has_video_ &&
       video_decoder_.open(reader_.get_video_codec_parameters()) !=
           DecoderStatus::Ok)
    {
        return fail_start("failed to initialize video decoder");
    }

    if(has_audio_ &&
       audio_decoder_.open(reader_.get_audio_codec_parameters()) !=
           DecoderStatus::Ok)
    {
        return fail_start("failed to initialize audio decoder");
    }

    if(!has_video_ && !has_audio_)
    {
        return fail_start(
            "media contains neither a supported video nor audio stream");
    }

    if(!transition_state(PlayerState::Idle, PlayerState::Playing))
    {
        return false;
    }

    running_.store(true);

    demuxEof_.store(false);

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

MediaInfo MediaPipeline::media_info() const
{
    return media_info_;
}








