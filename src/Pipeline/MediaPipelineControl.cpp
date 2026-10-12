#include "Pipeline/MediaPipeline.h"

#include "Common/Logger.h"

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <algorithm>
#include <cmath>

namespace
{
    const char* player_state_name(PlayerState state)
    {
        switch(state)
        {
        case PlayerState::Idle: return "Idle";
        case PlayerState::Opening: return "Opening";
        case PlayerState::Opened: return "Opened";
        case PlayerState::Ready: return "Ready";
        case PlayerState::Preparing: return "Preparing";
        case PlayerState::Playing: return "Playing";
        case PlayerState::Paused: return "Paused";
        case PlayerState::Seeking: return "Seeking";
        case PlayerState::Stopping: return "Stopping";
        case PlayerState::Stopped: return "Stopped";
        case PlayerState::Completed: return "Completed";
        case PlayerState::Error: return "Error";
        }
        return "Unknown";
    }
}

bool MediaPipeline::wait()
{
    {
        std::lock_guard<std::mutex> lock(state_mutex_);

        if(state_ != PlayerState::Playing &&
            state_ != PlayerState::Paused &&
            state_ != PlayerState::Seeking &&
            state_ != PlayerState::Stopping &&
            state_ != PlayerState::Stopped)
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

        if(state_ != PlayerState::Playing &&
            state_ != PlayerState::Paused &&
            state_ != PlayerState::Seeking)
        {
            LOG_ERROR(
                std::string("wait() finished in unexpected state: ") +
                player_state_name(state_));

            return false;
        }

        if(reason == PipelineExitReason::Completed)
        {
            LOG_INFO(
                std::string("Player state: ") +
                player_state_name(state_) +
                " -> Completed");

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

double MediaPipeline::audio_clock_seconds() const
{
    if(!audio_clock_.valid())
    {
        return 0.0;
    }

    return audio_clock_.seconds();
}


double MediaPipeline::position_seconds() const
{
    if(has_audio_)
    {
        // Audio Clock 是本次播放代次内的相对时间。
        // Seek 之后，需要加上媒体时间轴的起点。
        std::lock_guard<std::mutex> lock(seek_mutex_);

        const double origin =
            seek_target_seconds_.load();

        const double elapsed =
            audio_clock_seconds();

        const double position =
            origin + elapsed;

        if(!std::isfinite(position))
        {
            return 0.0;
        }

        return std::max(0.0, position);
    }

    if(has_video_)
    {
        return video_position_seconds_.load(
            std::memory_order_relaxed);
    }

    return 0.0;
}


std::optional<double> MediaPipeline::duration_seconds() const
{
    return reader_.duration_seconds();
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

    if(!has_audio_)
    {
        video_clock_.pause();
    }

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

    if(!has_audio_)
    {
        video_clock_.resume();
    }

    pause_cv_.notify_all();

    LOG_INFO("Pipeline resumed");

    return true;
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


bool MediaPipeline::set_volume(double volume)
{
    return audio_output_->set_volume(volume);
}

void MediaPipeline::set_muted(bool muted)
{
    audio_output_->set_muted(muted);
}

double MediaPipeline::volume() const
{
    return audio_output_->volume();
}

bool MediaPipeline::muted() const
{
    return audio_output_->muted();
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

    std::uint64_t next_generation;

    {
        std::lock_guard<std::mutex> lock(seek_mutex_);

        seek_target_seconds_.store(*seek_target);

        next_generation = seek_generation_.fetch_add(1) + 1;

        if(video_output_)
        {
            video_output_->set_generation(next_generation);
        }
    }

    dispatcher_.set_generation(next_generation);

    audio_clock_.invalidate();

    video_clock_.invalidate();

    LOG_INFO("Seek generation changed to " + std::to_string(next_generation));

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