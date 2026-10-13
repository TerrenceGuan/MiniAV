
#include "Player/AsyncPlayerController.h"

#include <chrono>
#include <iostream>
#include <thread>
#include <atomic>
#include <cmath>
#include <vector>

namespace
{
constexpr const char* kMediaPath = "samples/BeatTest.mp4";

bool wait_for_state(
    AsyncPlayerController& controller,
    PlayerState expected,
    std::chrono::milliseconds timeout)
{
    const auto deadline =
        std::chrono::steady_clock::now() + timeout;

    while(std::chrono::steady_clock::now() < deadline)
    {
        if(controller.snapshot().state == expected)
        {
            return true;
        }

        std::this_thread::sleep_for(
            std::chrono::milliseconds(5));
    }

    return controller.snapshot().state == expected;
}

bool wait_for_close(
    AsyncPlayerController& controller,
    std::chrono::milliseconds timeout)
{
    const auto deadline =
        std::chrono::steady_clock::now() + timeout;

    while(std::chrono::steady_clock::now() < deadline)
    {
        if(controller.closed())
        {
            return true;
        }

        std::this_thread::sleep_for(
            std::chrono::milliseconds(5));
    }

    return controller.closed();
}

bool test_initial_state()
{
    AsyncPlayerController controller;

    return controller.snapshot().state == PlayerState::Idle;
}

bool test_invalid_seek()
{
    AsyncPlayerController controller;

    return !controller.submit({
        PlayerCommandType::Seek, "", -1.0
    });
}

bool test_async_open_and_stop()
{
    AsyncPlayerController controller;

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
    AsyncPlayerController controller;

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
    AsyncPlayerController controller;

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

    return controller.snapshot().state == PlayerState::Stopped;
}


bool test_rapid_seek_submission()
{
    AsyncPlayerController controller;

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

    const auto pending = controller.pending_command_count();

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
        AsyncPlayerController controller;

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

bool test_concurrent_snapshot_reads()
{
    AsyncPlayerController controller;

    if(!controller.submit({
        PlayerCommandType::Open,
        kMediaPath,
        0.0
    }))
    {
        return false;
    }

    std::atomic<bool> running{true};
    std::atomic<bool> valid{true};

    constexpr int kReaderCount = 4;

    std::vector<std::thread> readers;
    readers.reserve(kReaderCount);

    for(int i = 0; i < kReaderCount; ++i)
    {
        readers.emplace_back([&]()
        {
            while(running.load())
            {
                const auto snapshot = controller.snapshot();

                if(!std::isfinite(snapshot.position_seconds) ||
                   snapshot.position_seconds < 0.0)
                {
                    valid.store(false);
                    break;
                }

                if(!std::isfinite(snapshot.duration_seconds) ||
                   snapshot.duration_seconds < 0.0)
                {
                    valid.store(false);
                    break;
                }
            }
        });
    }

    // 与后台 Snapshot 读取同时提交控制命令。
    for(int i = 0; i < 100; ++i)
    {
        if(!controller.submit({
            PlayerCommandType::Seek,
            "",
            static_cast<double>(i % 10)
        }))
        {
            valid.store(false);
            break;
        }
    }

    // 控制线程继续运行一小段时间。
    std::this_thread::sleep_for(
        std::chrono::milliseconds(100));

    controller.request_close();

    const bool close_completed = wait_for_close(
        controller,
        std::chrono::seconds(5));

    running.store(false);

    for(auto& reader : readers)
    {
        reader.join();
    }

    if(!close_completed)
    {
        std::cerr << "Concurrent snapshot: Close timed out\n";
        return false;
    }

    if(!valid.load())
    {
        std::cerr << "Concurrent snapshot: invalid data\n";
        return false;
    }

    return true;
}

bool wait_for_command_phase(
    AsyncPlayerController& controller,
    std::uint64_t command_id,
    CommandPhase expected,
    std::chrono::milliseconds timeout)
{
    const auto deadline =
        std::chrono::steady_clock::now() + timeout;

    while(std::chrono::steady_clock::now() < deadline)
    {
        const auto status = controller.status();

        if(status.command.id == command_id &&
           status.command.phase == expected)
        {
            return true;
        }

        if(status.command.id != command_id)
        {
            return false;
        }

        std::this_thread::sleep_for(
            std::chrono::milliseconds(5));
    }

    return false;
}

bool test_command_success_status()
{
    AsyncPlayerController controller;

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
    AsyncPlayerController controller;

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

bool test_bounded_queue_and_stop_priority()
{
    AsyncPlayerController controller;

    constexpr int kAttempts = 5000;

    for(int i = 0; i < kAttempts; ++i)
    {
        // Pause 在没有会话时会执行失败，
        // 这里主要制造命令队列压力。
        controller.submit({
            PlayerCommandType::Pause, "", 0.0
        });

        if(controller.pending_command_count() >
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
    if(!test_initial_state() ||
       !test_invalid_seek() ||
       !test_async_open_and_stop() ||
       !test_close_rejects_commands() ||
       !test_close_during_playback()|| 
       !test_rapid_seek_submission()|| 
       !test_open_close_race()|| 
       !test_concurrent_snapshot_reads()|| 
       !test_command_success_status()|| 
       !test_command_failure_status()|| 
       !test_bounded_queue_and_stop_priority())
    {
        return 1;
    }

    std::cout << "AsyncPlayerController checks passed\n";
    return 0;
}
