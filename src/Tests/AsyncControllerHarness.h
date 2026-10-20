#pragma once

#include "Player/AsyncPlayerController.h"
#include "Tests/Support/TestWait.h"

#include <chrono>
#include <mutex>
#include <utility>

// Test-only synchronous facade. Production code uses AsyncPlayerController
// directly; this adapter keeps lifecycle tests concise without restoring a
// second production controller layer.
class SynchronousControllerHarness
{
public:
    explicit SynchronousControllerHarness(
        AsyncPlayerController::PipelineFactory factory)
        : controller_(std::move(factory))
    {
    }

    bool open(const std::string& filename)
    {
        PlayerCommand command;
        command.type = PlayerCommandType::Open;
        command.filename = filename;
        return execute(std::move(command));
    }

    bool pause()
    {
        PlayerCommand command;
        command.type = PlayerCommandType::Pause;
        return execute(std::move(command));
    }

    bool resume()
    {
        PlayerCommand command;
        command.type = PlayerCommandType::Resume;
        return execute(std::move(command));
    }

    bool seek(double seconds)
    {
        PlayerCommand command;
        command.type = PlayerCommandType::Seek;
        command.seconds = seconds;
        return execute(std::move(command));
    }

    bool stop()
    {
        PlayerCommand command;
        command.type = PlayerCommandType::Stop;
        return execute(std::move(command));
    }

    bool set_volume(double volume)
    {
        PlayerCommand command;
        command.type = PlayerCommandType::SetVolume;
        command.volume = volume;
        return execute(std::move(command));
    }

    void set_muted(bool muted)
    {
        PlayerCommand command;
        command.type = PlayerCommandType::SetMuted;
        command.muted = muted;
        execute(std::move(command));
    }

    PlayerSnapshot snapshot() const
    {
        return controller_.status().player;
    }

private:
    bool execute(PlayerCommand command)
    {
        std::lock_guard<std::mutex> command_lock(command_mutex_);

        if(!controller_.submit(std::move(command)))
        {
            return false;
        }

        const std::uint64_t command_id = controller_.status().command.id;
        CommandStatus final_status;
        const bool completed = miniav::test::wait_until(
            [this, command_id, &final_status]()
        {
            final_status = controller_.status().command;

            if(final_status.id != command_id)
            {
                return false;
            }

            return final_status.phase == CommandPhase::Succeeded ||
                   final_status.phase == CommandPhase::Failed ||
                   final_status.phase == CommandPhase::Cancelled;
        },
            std::chrono::seconds(30),
            std::chrono::milliseconds(2));

        return completed && final_status.phase == CommandPhase::Succeeded;
    }

private:
    mutable std::mutex command_mutex_;
    AsyncPlayerController controller_;
};
