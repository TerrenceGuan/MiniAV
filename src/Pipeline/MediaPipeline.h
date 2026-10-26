#pragma once

#include "Audio/AudioOutput.h"
#include "Video/VideoOutput.h"
#include "Decoder/FfmpegDecoder.h"
#include "Media/MediaReader.h"
#include "Pipeline/PacketDispatcher.h"
#include "Queue/FrameQueue.h"
#include "Queue/PacketQueue.h"
#include "Queue/AudioQueue.h"
#include "Decoder/AudioResampler.h"
#include "Clock/PlaybackClock.h"
#include "Sync/VideoSync.h"
#include "Common/PlayerState.h"
#include "Media/MediaInfo.h"

#include <thread>
#include <atomic>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <array>
#include <optional>
#include <string>
#include <cstdint>

enum class WorkerExitReason
{
    Completed,
    Cancelled,
    Error
};

enum class PipelineExitReason
{
    None,
    Completed,
    Stopped,
    Error
};

enum class WorkerKind
{
    Demux,
    VideoDecode,
    AudioDecode,
    AudioRender,
    VideoRender,
    Count
};

struct PipelineMetricsSnapshot
{
    QueueMetrics video_packets;
    QueueMetrics audio_packets;
    QueueMetrics video_frames;
    QueueMetrics audio_pcm;

    std::size_t total_current_queue_bytes = 0;
    std::size_t sum_of_queue_peak_bytes = 0;

    std::size_t video_dropped_frames = 0;
    std::size_t video_peak_consecutive_drops = 0;
    double video_total_wait_seconds = 0.0;
    double video_worst_late_seconds = 0.0;
    double max_join_seconds = 0.0;
};

class MediaPipeline
{
public:

    MediaPipeline();

    MediaPipeline(
        std::unique_ptr<AudioOutput> audio_output,
        std::unique_ptr<VideoOutput> video_output);

    ~MediaPipeline();

    bool start(const std::string& filename);
    void set_io_interrupt(std::shared_ptr<PlaybackIoInterrupt> interrupt);

    bool wait();
    bool stop();

    bool pause();   
    bool resume();
    bool seek(double seconds);

    bool set_volume(double volume);
    void set_muted(bool muted);

    std::optional<double> duration_seconds() const;
    MediaInfo media_info() const;
    PlayerState state() const;

    PipelineExitReason exit_reason() const;
    std::string error_message() const;
    void set_final_exit_reason(PipelineExitReason reason);

    PipelineMetricsSnapshot metrics_snapshot() const;
    void log_cache_metrics(const char* reason);

    bool ready_to_finalize() const;

    double position_seconds() const;
private:
    AudioClockSnapshot current_audio_clock() const;
    void clear_pipeline_for_seek();
    bool handle_pending_seek();

    bool has_joinable_threads() const;
    void request_cancel();  
    void join_threads();

    void report_error(const std::string& source, const std::string& message);
    bool fail_start(const std::string& message);
    void record_worker_exit(WorkerKind worker, WorkerExitReason reason);
    void reset_exit_state();
    PipelineExitReason aggregate_exit_reason() const;

    bool transition_state(PlayerState expected, PlayerState next);
    static bool is_valid_transition(PlayerState from, PlayerState to);
    bool wait_if_paused();
    bool transition_to_stopping();

    WorkerExitReason demux_worker();
    WorkerExitReason video_decode_worker();
    WorkerExitReason audio_decode_worker();
    WorkerExitReason audio_render_worker();
    WorkerExitReason video_render_worker();

private:
    MediaReader reader_;
    MediaInfo media_info_;

    PacketQueue video_packet_queue_;
    PacketQueue audio_packet_queue_;

    PacketDispatcher dispatcher_;

    FfmpegDecoder video_decoder_;
    FfmpegDecoder audio_decoder_;

    AudioResampler audio_resampler_;

    PlaybackClock video_clock_;

    AudioQueue audio_queue_;
    std::unique_ptr<AudioOutput> audio_output_;

    FrameQueue frame_queue_;
    std::unique_ptr<VideoOutput> video_output_;

    // 当前视频流的 FFmpeg time_base，用于把 AVFrame::pts 转成秒。
    AVRational video_time_base_{0, 1};
    AVRational audio_time_base_{0, 1};

    bool has_video_ = false;
    bool has_audio_ = false;

    std::thread demux_thread_;
    std::thread video_decode_thread_;
    std::thread audio_decode_thread_;
    std::thread audio_consumer_thread_;
    std::thread video_consumer_thread_;

    std::atomic<bool> running_{false};
    std::atomic<bool> demuxEof_{false};

    std::atomic<std::uint64_t> seek_generation_{0};
    std::atomic<double> seek_target_seconds_{0.0};

    std::atomic<std::size_t> video_dropped_frames_{0};
    std::atomic<std::size_t> video_peak_consecutive_drops_{0};
    std::atomic<double> video_total_wait_seconds_{0.0};
    std::atomic<double> video_worst_late_seconds_{0.0};
    std::atomic<double> max_join_seconds_{0.0};

    std::atomic<double> video_position_seconds_{0.0};
    double video_start_seconds_ = 0.0;

    mutable std::mutex state_mutex_;
    mutable std::mutex join_mutex_;
    mutable std::mutex exit_mutex_;
    mutable std::mutex seek_mutex_;

    std::array<
        std::optional<WorkerExitReason>,
        static_cast<std::size_t>(WorkerKind::Count)> worker_exit_reasons_{};

    PipelineExitReason exit_reason_{PipelineExitReason::None};

    std::string error_message_;

    std::condition_variable pause_cv_;

    PlayerState state_{PlayerState::Idle};
    PlayerState seek_resume_state_{PlayerState::Playing};

    std::optional<double> pending_seek_seconds_;


};
