
#include "Player/AsyncPlayerController.h"
#include "Tests/Support/TestPipeline.h"
#include "Tests/Support/TestRunner.h"
#include "Tests/Support/TestWait.h"

#include <chrono>
#include <future>
#include <iostream>

namespace
{
constexpr const char* kMediaPath = "samples/BeatTest.mp4";

// Scope: asynchronous command admission, ordering, status reporting and
// close races. Session snapshots and lifecycle semantics live in
// PlayerSessionTest; deterministic data races live in R5ConcurrencyTest.

bool wait_for_state(
    AsyncPlayerController& controller,
    PlayerState expected,
    std::chrono::milliseconds timeout)
{
    return miniav::test::wait_until(
        [&controller, expected]()
        {
            return controller.status().player.state == expected;
        },
        timeout,
        std::chrono::milliseconds(5));
}

bool wait_for_close(
    AsyncPlayerController& controller,
    std::chrono::milliseconds timeout)
{
    return miniav::test::wait_until(
        [&controller]()
        {
            return controller.status().closed;
        },
        timeout,
        std::chrono::milliseconds(5));
}

bool test_async_open_and_stop()
{
    AsyncPlayerController controller(
        miniav::test::make_test_pipeline_factory());

    if(!controller.submit({
        PlayerCommandType::Open, kMediaPath, 0.0
    }))
    {
        std::cerr << "Async Open submission failed\n";
        return false;
    }

    if(!wait_for_state(
        controller,
        PlayerState::Playing,
        std::chrono::seconds(5)))
    {
        std::cerr << "Async Open did not reach Playing\n";
        return false;
    }

    if(!controller.submit({
        PlayerCommandType::Stop, "", 0.0
    }))
    {
        std::cerr << "Async Stop submission failed\n";
        return false;
    }

    if(!wait_for_state(
        controller,
        PlayerState::Stopped,
        std::chrono::seconds(5)))
    {
        std::cerr << "Async Stop did not reach Stopped\n";
        return false;
    }

    return true;
}

bool test_close_rejects_commands()
{
    AsyncPlayerController controller(
        miniav::test::make_test_pipeline_factory());

    controller.request_close();
    controller.request_close();

    if(controller.submit({
        PlayerCommandType::Open, kMediaPath, 0.0
    }))
    {
        std::cerr << "Command accepted after Close\n";
        return false;
    }

    if(!wait_for_close(
        controller,
        std::chrono::seconds(5)))
    {
        std::cerr << "Controller did not close\n";
        return false;
    }

    return true;
}

bool test_close_during_playback()
{
    AsyncPlayerController controller(
        miniav::test::make_test_pipeline_factory());

    if(!controller.submit({
        PlayerCommandType::Open, kMediaPath, 0.0
    }))
    {
        return false;
    }

    if(!wait_for_state(
        controller,
        PlayerState::Playing,
        std::chrono::seconds(5)))
    {
        std::cerr << "Playback did not start\n";
        return false;
    }

    controller.request_close();

    if(!wait_for_close(
        controller,
        std::chrono::seconds(5)))
    {
        std::cerr << "Close during playback timed out\n";
        return false;
    }

    return controller.status().player.state == PlayerState::Stopped;
}


bool test_rapid_seek_submission()
{
    AsyncPlayerController controller(
        miniav::test::make_test_pipeline_factory());

    constexpr int kSeekCount = 1000;

    for(int i = 0; i < kSeekCount; ++i)
    {
        if(!controller.submit({
            PlayerCommandType::Seek,
            "",
            static_cast<double>(i)
        }))
        {
            std::cerr << "Rapid Seek submission failed\n";
            return false;
        }
    }

    const auto pending = controller.status().pending_commands;

    // Worker 可能已经取走命令，因此允许为 0。
    // 但连续 Seek 合并后，不应积压数百个命令。
    if(pending > 1)
    {
        std::cerr
            << "Too many pending Seek commands: "
            << pending << '\n';

        return false;
    }

    controller.request_close();

    return wait_for_close(
        controller,
        std::chrono::seconds(5));
}

bool test_open_close_race()
{
    constexpr int kIterations = 20;

    for(int i = 0; i < kIterations; ++i)
    {
        AsyncPlayerController controller(
            miniav::test::make_test_pipeline_factory());

        if(!controller.submit({
            PlayerCommandType::Open,
            kMediaPath,
            0.0
        }))
        {
            std::cerr << "Open submission failed\n";
            return false;
        }

        // 不等待 Playing，立即申请关闭。
        controller.request_close();

        // Close 后不允许接收新命令。
        if(controller.submit({
            PlayerCommandType::Pause,
            "",
            0.0
        }))
        {
            std::cerr << "Command accepted after Close\n";
            return false;
        }

        if(!wait_for_close(
            controller,
            std::chrono::seconds(5)))
        {
            std::cerr
                << "Open/Close race timed out at iteration "
                << i << '\n';

            return false;
        }
    }

    return true;
}

bool wait_for_command_phase(
    AsyncPlayerController& controller,
    std::uint64_t command_id,
    CommandPhase expected,
    std::chrono::milliseconds timeout)
{
    bool superseded = false;
    const bool completed = miniav::test::wait_until(
        [&controller, command_id, expected, &superseded]()
    {
        const auto status = controller.status();

        if(status.command.id == command_id &&
           status.command.phase == expected)
        {
            return true;
        }

        if(status.command.id != command_id)
        {
            superseded = true;
            return true;
        }

        return false;
    },
        timeout,
        std::chrono::milliseconds(5));

    return completed && !superseded;
}

bool test_command_success_status()
{
    AsyncPlayerController controller(
        miniav::test::make_test_pipeline_factory());

    // 没有播放会话时，Stop 是成功的空操作。
    if(!controller.submit({
        PlayerCommandType::Stop, "", 0.0
    }))
    {
        return false;
    }

    const auto submitted = controller.status();

    if(submitted.command.id == 0 ||
       submitted.command.type != PlayerCommandType::Stop)
    {
        std::cerr << "Invalid Stop command metadata\n";
        return false;
    }

    if(!wait_for_command_phase(
        controller,
        submitted.command.id,
        CommandPhase::Succeeded,
        std::chrono::seconds(5)))
    {
        std::cerr << "Stop command did not succeed\n";
        return false;
    }

    return controller.status().player.state == PlayerState::Idle;
}

bool test_command_failure_status()
{
    AsyncPlayerController controller(
        miniav::test::make_test_pipeline_factory());

    if(!controller.submit({
        PlayerCommandType::Open,
        "nonexistent_async_command_test.mp4",
        0.0
    }))
    {
        return false;
    }

    const auto submitted = controller.status();

    if(!wait_for_command_phase(
        controller,
        submitted.command.id,
        CommandPhase::Failed,
        std::chrono::seconds(5)))
    {
        std::cerr << "Open failure was not reported\n";
        return false;
    }

    const auto status = controller.status();

    if(status.player.state != PlayerState::Error ||
       status.command.error_message.empty())
    {
        std::cerr << "Missing command failure details\n";
        return false;
    }

    return true;
}

bool expect_factory_open_failure(
    AsyncPlayerController::PipelineFactory factory,
    const char* expected_error)
{
    AsyncPlayerController controller(std::move(factory));

    if(!controller.submit({PlayerCommandType::Open, kMediaPath, 0.0}))
    {
        return false;
    }

    const std::uint64_t command_id = controller.status().command.id;

    if(!wait_for_command_phase(
           controller,
           command_id,
           CommandPhase::Failed,
           std::chrono::seconds(5)))
    {
        return false;
    }

    const auto status = controller.status();
    return status.player.state == PlayerState::Error &&
           status.command.error_message.find(expected_error) !=
               std::string::npos;
}

bool test_pipeline_factory_failures()
{
    if(!expect_factory_open_failure(
           AsyncPlayerController::PipelineFactory{},
           "not configured"))
    {
        std::cerr << "Empty pipeline factory failure was not reported\n";
        return false;
    }

    if(!expect_factory_open_failure(
           []()
           {
               return std::unique_ptr<MediaPipeline>{};
           },
           "returned null"))
    {
        std::cerr << "Null pipeline factory result was not reported\n";
        return false;
    }

    return expect_factory_open_failure(
        []()
        {
            miniav::test::TestAudioOutputOptions options;
            options.fail_set_volume = true;
            return std::make_unique<MediaPipeline>(
                std::make_unique<miniav::test::TestAudioOutput>(options),
                std::make_unique<miniav::test::TestVideoOutput>());
        },
        "saved volume");
}

bool test_close_cancels_queued_command_status()
{
    std::promise<void> factory_entered;
    auto entered = factory_entered.get_future();
    std::promise<void> release_factory;
    auto release = release_factory.get_future().share();

    AsyncPlayerController controller(
        [&factory_entered, release]() mutable
        {
            factory_entered.set_value();
            release.wait();
            return miniav::test::make_test_pipeline_ptr();
        });

    if(!controller.submit({PlayerCommandType::Open, kMediaPath, 0.0}) ||
       entered.wait_for(std::chrono::seconds(5)) != std::future_status::ready)
    {
        release_factory.set_value();
        return false;
    }

    if(!controller.submit({PlayerCommandType::Pause, "", 0.0}))
    {
        release_factory.set_value();
        return false;
    }

    const auto queued = controller.status().command;
    controller.request_close();
    const auto cancelled = controller.status().command;

    const bool valid =
        queued.phase == CommandPhase::Queued &&
        cancelled.id == queued.id &&
        cancelled.type == PlayerCommandType::Pause &&
        cancelled.phase == CommandPhase::Cancelled &&
        !cancelled.error_message.empty();

    release_factory.set_value();

    if(!valid)
    {
        std::cerr << "Queued command did not retain Cancelled status\n";
        return false;
    }

    return wait_for_close(controller, std::chrono::seconds(5));
}

bool test_bounded_queue_and_stop_priority()
{
    AsyncPlayerController controller(
        miniav::test::make_test_pipeline_factory());

    constexpr int kAttempts = 5000;

    for(int i = 0; i < kAttempts; ++i)
    {
        // Pause 在没有会话时会执行失败，
        // 这里主要制造命令队列压力。
        controller.submit({
            PlayerCommandType::Pause, "", 0.0
        });

        if(controller.status().pending_commands >
           AsyncPlayerController::kMaxPendingCommands)
        {
            std::cerr << "Command queue exceeded capacity\n";
            return false;
        }
    }

    // 无论队列是否已满，Stop 都应该被接受。
    if(!controller.submit({
        PlayerCommandType::Stop, "", 0.0
    }))
    {
        std::cerr << "Stop rejected under queue pressure\n";
        return false;
    }

    const auto submitted = controller.status();

    // Stop 已取走则为 0，否则应该只有它自己。
    if(submitted.pending_commands > 1)
    {
        std::cerr << "Stop did not clear pending commands\n";
        return false;
    }

    if(!wait_for_command_phase(
        controller,
        submitted.command.id,
        CommandPhase::Succeeded,
        std::chrono::seconds(5)))
    {
        std::cerr << "Priority Stop did not complete\n";
        return false;
    }

    return true;
}


}

int main()
{
    const miniav::test::TestCase tests[] = {
        {"async open and stop", test_async_open_and_stop},
        {"close rejects commands", test_close_rejects_commands},
        {"close during playback", test_close_during_playback},
        {"rapid seek submission", test_rapid_seek_submission},
        {"open close race", test_open_close_race},
        {"command success status", test_command_success_status},
        {"command failure status", test_command_failure_status},
        {"pipeline factory failures", test_pipeline_factory_failures},
        {"close cancels queued command status", test_close_cancels_queued_command_status},
        {"bounded queue and stop priority", test_bounded_queue_and_stop_priority}
    };

    return miniav::test::run_test_cases(
        "AsyncPlayerController",
        tests);
}
