
#include "Player/AsyncPlayerController.h"
#include "Pipeline/MediaPipeline.h"

#include <chrono>
#include <cmath>
#include <exception>
#include <utility>

AsyncPlayerController::AsyncPlayerController()
    : AsyncPlayerController(
        []()
        {
            return std::make_unique<MediaPipeline>();
        })
{
}

AsyncPlayerController::AsyncPlayerController(PipelineFactory factory)
    : pipeline_factory_(std::move(factory)),
      worker_(&AsyncPlayerController::worker_loop, this)
{
}

AsyncPlayerController::~AsyncPlayerController()
{
    request_close();

    if(worker_.joinable())
    {
        worker_.join();
    }
}

bool AsyncPlayerController::submit(PlayerCommand command)
{
    if(command.type == PlayerCommandType::Seek &&
        (!std::isfinite(command.seconds) || command.seconds < 0.0))
    {
        return false;
    }

    if(command.type == PlayerCommandType::SetVolume &&
        (!std::isfinite(command.volume) || command.volume < 0.0 || command.volume > 1.0))
    {
        return false;
    }

    if(command.type == PlayerCommandType::Open && command.filename.empty())
    {
        return false;
    }

    std::shared_ptr<PlaybackIoInterrupt> interrupt;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if(close_requested_)
        {
            return false;
        }

        const bool merge_seek =
            command.type == PlayerCommandType::Seek &&
            !commands_.empty() &&
            commands_.back().command.type == PlayerCommandType::Seek;

        const bool merge_volume =
            command.type == PlayerCommandType::SetVolume &&
            !commands_.empty() &&
            commands_.back().command.type == PlayerCommandType::SetVolume;

        // Stop 可以越过尚未执行的普通命令。
        // 其他命令必须遵守队列容量限制。
        if(command.type != PlayerCommandType::Stop && !merge_seek && !merge_volume &&
            commands_.size() >= kMaxPendingCommands)
        {
            return false;
        }

        QueuedCommand queued;
        queued.id = next_command_id_;
        queued.command = std::move(command);

        const PlayerCommandType type = queued.command.type;

        if(type == PlayerCommandType::Stop)
        {
            // 取消尚未执行的旧命令。
            stop_pending_ = true;
            interrupt = active_io_interrupt_;
            commands_.clear();
            commands_.push_back(std::move(queued));
        }
        else if(merge_seek || merge_volume )
        {
            // 只合并队尾连续的 Seek。
            commands_.back() = std::move(queued);
        }
        else
        {
            commands_.push_back(std::move(queued));
        }

        latest_command_.id = next_command_id_;
        latest_command_.type = type;
        latest_command_.phase = CommandPhase::Queued;
        latest_command_.error_message.clear();

        ++next_command_id_;
    }

    if(interrupt)
        interrupt->request_stop();
    cv_.notify_one();
    return true;
}

AsyncPlayerStatus AsyncPlayerController::status() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    AsyncPlayerStatus result;

    result.player = latest_snapshot_;
    result.command = latest_command_;
    result.pending_commands = commands_.size();
    result.closed = closed_;

    return result;
}

void AsyncPlayerController::request_close()
{
    std::shared_ptr<PlaybackIoInterrupt> interrupt;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if(close_requested_)
        {
            return;
        }

        close_requested_ = true;
        interrupt = active_io_interrupt_;
        commands_.clear();

        if(latest_command_.phase == CommandPhase::Queued)
        {
            latest_command_.phase = CommandPhase::Cancelled;
            latest_command_.error_message = "Command cancelled by Close";
        }
    }

    if(interrupt)
        interrupt->request_stop();
    cv_.notify_one();
}

void AsyncPlayerController::publish_current_snapshot()
{
    const PlayerSnapshot snapshot = make_player_snapshot();
    std::lock_guard<std::mutex> lock(mutex_);
    latest_snapshot_ = snapshot;
}

PlayerSnapshot AsyncPlayerController::make_player_snapshot() const
{
    PlayerSnapshot result;
    result.volume = volume_;
    result.muted = muted_;

    if(!pipeline_)
    {
        if(!last_error_.empty())
        {
            result.state = PlayerState::Error;
            result.error_message = last_error_;
        }

        return result;
    }

    result.media_info = pipeline_->media_info();
    result.state = pipeline_->state();
    result.position_seconds = pipeline_->position_seconds();
    result.duration_seconds = pipeline_->duration_seconds();

    result.error_message = pipeline_->error_message();

    if(!result.error_message.empty())
    {
        result.state = PlayerState::Error;
    }
    else if(!last_error_.empty())
    {
        result.error_message = last_error_;
    }

    return result;
}

bool AsyncPlayerController::stop_pipeline()
{
    if(!pipeline_)
    {
        return true;
    }

    const PlayerState state = pipeline_->state();

    if(state == PlayerState::Playing ||
       state == PlayerState::Paused ||
       state == PlayerState::Seeking)
    {
        return pipeline_->stop();
    }

    if(state == PlayerState::Stopping || state == PlayerState::Error)
    {
        return false;
    }

    return true;
}

bool AsyncPlayerController::open_pipeline(const std::string& filename)
{
    if(filename.empty())
    {
        last_error_ = "Media path is empty";
        return false;
    }

    if(pipeline_)
    {
        stop_pipeline();
        pipeline_.reset();
    }

    auto interrupt = std::make_shared<PlaybackIoInterrupt>();
    bool cancel_before_open = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        active_io_interrupt_ = interrupt;
        cancel_before_open = close_requested_ || stop_pending_;
    }
    if(cancel_before_open)
        interrupt->request_stop();

    if(!pipeline_factory_)
    {
        last_error_ = "Pipeline factory is not configured";
        return false;
    }

    auto next = pipeline_factory_();

    if(!next)
    {
        last_error_ = "Pipeline factory returned null";
        return false;
    }

    next->set_io_interrupt(interrupt);

    if(!next->set_volume(volume_))
    {
        last_error_ = "Failed to apply saved volume";
        return false;
    }

    next->set_muted(muted_);

    if(!next->start(filename))
    {
        if(interrupt->interrupted() && !interrupt->timed_out()) {
            last_error_.clear();
            return false;
        }
        last_error_ = next->error_message();

        if(last_error_.empty())
        {
            last_error_ = "Failed to start playback: " + filename;
        }

        return false;
    }

    pipeline_ = std::move(next);
    last_error_.clear();
    return true;
}

bool AsyncPlayerController::execute_command(const PlayerCommand& command)
{
    switch(command.type)
    {
    case PlayerCommandType::Open:
        return open_pipeline(command.filename);

    case PlayerCommandType::Pause:
        return pipeline_ && pipeline_->pause();

    case PlayerCommandType::Resume:
        return pipeline_ && pipeline_->resume();

    case PlayerCommandType::Seek:
        return pipeline_ && pipeline_->seek(command.seconds);

    case PlayerCommandType::Stop:
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_pending_ = false;
        }
        if (!pipeline_) {
            last_error_.clear();
            return true;
        }
        return stop_pipeline();

    case PlayerCommandType::SetVolume:
        if(pipeline_ && !pipeline_->set_volume(command.volume))
        {
            return false;
        }

        volume_ = command.volume;
        return true;

    case PlayerCommandType::SetMuted:
        if(pipeline_)
        {
            pipeline_->set_muted(command.muted);
        }

        muted_ = command.muted;
        return true;
    }

    return false;
}

void AsyncPlayerController::finalize_pipeline_if_ready()
{
    if(pipeline_ && pipeline_->ready_to_finalize())
    {
        pipeline_->wait();
    }
}

void AsyncPlayerController::worker_loop()
{
    using namespace std::chrono_literals;
    while(true)
    {
        QueuedCommand item;
        bool has_command = false;

        {
            std::unique_lock<std::mutex> lock(mutex_);

            cv_.wait_for(lock, 33ms, [this]()
            {
                return close_requested_ || !commands_.empty();
            });

            if(close_requested_)
            {
                break;
            }

            if(!commands_.empty())
            {
                item = std::move(commands_.front());
                commands_.pop_front();
                has_command = true;

                if(latest_command_.id == item.id)
                {
                    latest_command_.phase = CommandPhase::Executing;
                }
            }
        }

        if(!has_command)
        {
            finalize_pipeline_if_ready();
            publish_current_snapshot();
            continue;
        }

        bool success = false;
        std::string exception_error;

        // Execute commands without holding the public status mutex.
        try
        {
            success = execute_command(item.command);
        }
        catch(const std::exception& e)
        {
            exception_error = e.what();
            request_close();
        }
        catch(...)
        {
            exception_error = "Unknown controller exception";
            request_close();
        }

        finalize_pipeline_if_ready();
        const PlayerSnapshot player = make_player_snapshot();

        {
            std::lock_guard<std::mutex> lock(mutex_);
            latest_snapshot_ = player;

            // An older command cannot overwrite the status of a newer one.
            if(latest_command_.id == item.id)
            {
                latest_command_.phase =
                    success ? CommandPhase::Succeeded : CommandPhase::Failed;

                if(!success)
                {
                    if(!exception_error.empty())
                    {
                        latest_command_.error_message = exception_error;
                    }
                    else if(!player.error_message.empty())
                    {
                        latest_command_.error_message = player.error_message;
                    }
                    else
                    {
                        latest_command_.error_message = "Command execution failed";
                    }
                }
                else
                {
                    latest_command_.error_message.clear();
                }
            }
        }
    }

    // Close performs ordered reclamation on the same worker that owns the
    // session. Preserve an Error snapshot if shutdown follows a pipeline
    // failure.
    stop_pipeline();
    publish_current_snapshot();
    pipeline_.reset();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
    }

    cv_.notify_all();
}
