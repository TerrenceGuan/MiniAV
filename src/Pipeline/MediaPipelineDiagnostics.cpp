#include "Pipeline/MediaPipeline.h"

#include "Common/Logger.h"

#include <chrono>
#include <mutex>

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
        std::chrono::duration<double>(std::chrono::steady_clock::now() - join_start).count();

    double previous_max = max_join_seconds_.load(std::memory_order_relaxed);

    while(previous_max < elapsed_seconds &&
          !max_join_seconds_.compare_exchange_weak(
              previous_max,
              elapsed_seconds,
              std::memory_order_relaxed))
    {
    }
}

void MediaPipeline::report_error(const std::string& source,const std::string& message)
{
    bool first_error = false;

    {
        std::lock_guard<std::mutex> lock(exit_mutex_);

        //只保存第一个真正的错误。
        //后续线程通常会因为 request_cancel() 而跟着退出，那些 Cancelled 只是传播结果，不应该覆盖第一现场。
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

bool MediaPipeline::fail_start(const std::string& message)
{
    {
        std::lock_guard<std::mutex> lock(exit_mutex_);
        exit_reason_ = PipelineExitReason::Error;
        error_message_ = "MediaPipeline: " + message;
    }

    LOG_ERROR(error_message());

    if(!transition_state(PlayerState::Idle, PlayerState::Error))
    {
        LOG_ERROR("Failed to transition from Idle to Error");
    }

    return false;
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

void MediaPipeline::set_final_exit_reason(PipelineExitReason reason)
{
    std::lock_guard<std::mutex> lock(exit_mutex_);

    if(exit_reason_ == PipelineExitReason::None)
    {
        exit_reason_ = reason;
    }
}

PipelineMetricsSnapshot MediaPipeline::metrics_snapshot() const
{
    PipelineMetricsSnapshot snapshot;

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

    snapshot.video_dropped_frames = video_dropped_frames_.load(std::memory_order_relaxed);
    snapshot.video_peak_consecutive_drops = video_peak_consecutive_drops_.load(std::memory_order_relaxed);
    snapshot.video_total_wait_seconds = video_total_wait_seconds_.load(std::memory_order_relaxed);
    snapshot.video_worst_late_seconds = video_worst_late_seconds_.load(std::memory_order_relaxed);
    snapshot.max_join_seconds = max_join_seconds_.load(std::memory_order_relaxed);

    return snapshot;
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

bool MediaPipeline::ready_to_finalize() const
{
    const PlayerState current = state();

    if(current != PlayerState::Playing &&
       current != PlayerState::Paused &&
       current != PlayerState::Seeking)
    {
        return false;
    }

    std::lock_guard<std::mutex> lock(exit_mutex_);

    for(const auto& reason : worker_exit_reasons_)
    {
        if(!reason.has_value())
        {
            return false;
        }
    }

    return true;
}
