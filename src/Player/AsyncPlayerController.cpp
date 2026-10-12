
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

AsyncPlayerController::AsyncPlayerController(PlayerController::PipelineFactory factory)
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

    cv_.notify_one();
    return true;
}

PlayerSnapshot AsyncPlayerController::snapshot() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return latest_snapshot_;
}

AsyncPlayerStatus AsyncPlayerController::status() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    AsyncPlayerStatus result;

    result.player = latest_snapshot_;
    result.command = latest_command_;
    result.pending_commands = commands_.size();
    result.close_requested = close_requested_;
    result.closed = closed_;

    return result;
}

std::size_t AsyncPlayerController::pending_command_count() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return commands_.size();
}

void AsyncPlayerController::request_close()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if(close_requested_)
        {
            return;
        }

        close_requested_ = true;
        commands_.clear();

        if(latest_command_.phase == CommandPhase::Queued)
        {
            latest_command_.phase = CommandPhase::Cancelled;
            latest_command_.error_message = "Command cancelled by Close";
        }
    }

    cv_.notify_one();
}

bool AsyncPlayerController::closed() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return closed_;
}

void AsyncPlayerController::publish_snapshot(const PlayerSnapshot& snapshot)
{
    std::lock_guard<std::mutex> lock(mutex_);
    latest_snapshot_ = snapshot;
}

void AsyncPlayerController::worker_loop()
{
    using namespace std::chrono_literals;
    {
        PlayerController controller(pipeline_factory_);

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
                publish_snapshot(controller.snapshot());
                continue;
            }

            bool success = false;
            std::string exception_error;

            // 执行命令时不持有 AsyncPlayerController 的锁。
            try
            {
                switch(item.command.type)
                {
                case PlayerCommandType::Open:
                    success = controller.open(item.command.filename);
                    break;

                case PlayerCommandType::Pause:
                    success = controller.pause();
                    break;

                case PlayerCommandType::Resume:
                    success = controller.resume();
                    break;

                case PlayerCommandType::Seek:
                    success = controller.seek(
                        item.command.seconds);
                    break;

                case PlayerCommandType::Stop:
                    success = controller.stop();
                    break;
                

                case PlayerCommandType::SetVolume:
                    success = controller.set_volume(item.command.volume);
                    break;

                case PlayerCommandType::SetMuted:
                    controller.set_muted(item.command.muted);
                    success = true;
                    break;
                }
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

            const PlayerSnapshot player = controller.snapshot();

            {
                std::lock_guard<std::mutex> lock(mutex_);

                latest_snapshot_ = player;

                // 只更新最近一次提交的命令状态。
                // 旧命令不能覆盖较新命令的状态。
                if(latest_command_.id == item.id)
                {
                    latest_command_.phase = success ? CommandPhase::Succeeded : CommandPhase::Failed;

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

        // Close 之后执行有序回收。
        controller.stop();
        publish_snapshot(controller.snapshot());

        // 离开作用域时，PlayerController 析构。
        // 析构过程回收内部 wait_thread 和播放会话。
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
    }

    cv_.notify_all();
}
