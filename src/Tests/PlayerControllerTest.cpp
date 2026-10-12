
#include "Player/PlayerController.h"
#include "Audio/AudioOutput.h"
#include "Video/VideoOutput.h"
#include "Pipeline/MediaPipeline.h"

#include <atomic>
#include <memory>
#include <cmath>
#include <iostream>
#include <chrono>
#include <thread>


namespace
{
constexpr const char* kMediaPath = "samples/Test96.mp4";


class ControllerTestAudioOutput : public AudioOutput
{
public:
    bool open(int sample_rate, int channels) override
    {
        return sample_rate > 0 && channels > 0;
    }

    bool write(const AudioBuffer&) override
    {
        return !stop_requested_.load();
    }

    double clock_seconds() const override
    {
        return 0.0;
    }

    bool clock_started() const override
    {
        return true;
    }

    void request_stop() override
    {
        stop_requested_.store(true);
    }

    void close(AudioCloseMode) override
    {
    }

    void pause() override
    {
    }

    void resume() override
    {
    }

    void reset_for_seek() override
    {
    }


    bool set_volume(double volume) override
    {
        if(!std::isfinite(volume) ||
        volume < 0.0 ||
        volume > 1.0)
        {
            return false;
        }

        volume_ = volume;
        return true;
    }

    void set_muted(bool muted) override
    {
        muted_ = muted;
    }

    double volume() const override
    {
        return volume_;
    }

    bool muted() const override
    {
        return muted_;
    }

    

private:
    std::atomic<bool> stop_requested_{false};
    double volume_ = 1.0;
    bool muted_ = false;
};


class ControllerTestVideoOutput : public VideoOutput
{
public:
    explicit ControllerTestVideoOutput(bool fail_render)
        : fail_render_(fail_render)
    {
    }

    bool open(int width, int height) override
    {
        return width > 0 && height > 0;
    }

    bool render(const AVFrame&) override
    {
        return !fail_render_;
    }

    void close() override
    {
    }

private:
    bool fail_render_ = false;
};


bool test_runtime_error_then_reopen()
{
    int session_count = 0;

    PlayerController controller(
        [&session_count]() -> std::unique_ptr<MediaPipeline>
        {
            ++session_count;

            return std::make_unique<MediaPipeline>(
                std::make_unique<ControllerTestAudioOutput>(),
                std::make_unique<ControllerTestVideoOutput>(
                    session_count == 1));
        });

    // 第一会话：注入视频输出故障。
    if(!controller.open(kMediaPath))
    {
        std::cerr << "Runtime recovery: first open failed\n";
        return false;
    }

    const auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::seconds(5);

    bool observed_error = false;

    while(std::chrono::steady_clock::now() < deadline)
    {
        const auto snapshot = controller.snapshot();

        if(snapshot.state == PlayerState::Error)
        {
            if(snapshot.error_message.empty())
            {
                std::cerr << "Runtime error has no message\n";
                return false;
            }

            observed_error = true;
            break;
        }

        std::this_thread::sleep_for(
            std::chrono::milliseconds(5));
    }

    if(!observed_error)
    {
        std::cerr << "Runtime recovery: error timeout\n";
        return false;
    }

    // 第二会话：使用正常 VideoOutput。
    // Controller 必须先回收旧会话，再创建新会话。
    if(!controller.open(kMediaPath))
    {
        std::cerr << "Runtime recovery: reopen failed\n";
        return false;
    }

    const auto snapshot = controller.snapshot();

    if(snapshot.state != PlayerState::Playing)
    {
        std::cerr << "Runtime recovery: expected Playing\n";
        controller.stop();
        return false;
    }

    if(!snapshot.error_message.empty())
    {
        std::cerr << "Runtime recovery: old error leaked\n";
        controller.stop();
        return false;
    }

    if(session_count != 2)
    {
        std::cerr << "Runtime recovery: wrong session count\n";
        controller.stop();
        return false;
    }

    return controller.stop();
}


bool test_initial_snapshot()
{
    PlayerController controller;
    const auto snapshot = controller.snapshot();

    return snapshot.state == PlayerState::Idle &&
           snapshot.position_seconds == 0.0 &&
           !snapshot.duration_known &&
           snapshot.error_message.empty();
}

bool test_commands_without_session()
{
    PlayerController controller;

    if(controller.pause() ||
       controller.resume() ||
       controller.seek(5.0))
    {
        std::cerr << "Commands without session unexpectedly succeeded\n";
        return false;
    }

    // 没有播放会话，Stop 视为已经停止。
    return controller.stop() &&
           controller.snapshot().state == PlayerState::Idle;
}


bool test_invalid_open()
{
    PlayerController controller;

    if(controller.open(""))
    {
        return false;
    }

    auto snapshot = controller.snapshot();

    if(snapshot.state != PlayerState::Error ||
       snapshot.error_message.empty())
    {
        std::cerr << "Empty path error not reported\n";
        return false;
    }

    if(controller.open("nonexistent_controller_test_file.mp4"))
    {
        return false;
    }

    snapshot = controller.snapshot();

    if(snapshot.state != PlayerState::Error ||
       snapshot.error_message.empty())
    {
        std::cerr << "Missing file error not reported\n";
        return false;
    }

    // 失败后仍应可以打开正常媒体。
    if(!controller.open(kMediaPath))
    {
        std::cerr << "Recovery open failed\n";
        return false;
    }

    snapshot = controller.snapshot();

    if(snapshot.state != PlayerState::Playing ||
       !snapshot.error_message.empty())
    {
        std::cerr << "Recovery did not clear old error\n";
        controller.stop();
        return false;
    }

    return controller.stop();
}


bool test_open_pause_resume_stop()
{
    PlayerController controller;

    if(!controller.open(kMediaPath))
    {
        std::cerr << "Controller open failed\n";
        return false;
    }

    if(controller.snapshot().state != PlayerState::Playing)
    {
        std::cerr << "Expected Playing after open\n";
        controller.stop();
        return false;
    }

    if(!controller.pause())
    {
        std::cerr << "Controller pause failed\n";
        controller.stop();
        return false;
    }

    if(controller.snapshot().state != PlayerState::Paused)
    {
        std::cerr << "Expected Paused\n";
        controller.stop();
        return false;
    }

    if(controller.pause())
    {
        std::cerr << "Repeated pause unexpectedly succeeded\n";
        controller.stop();
        return false;
    }

    if(!controller.resume())
    {
        std::cerr << "Controller resume failed\n";
        controller.stop();
        return false;
    }

    if(controller.snapshot().state != PlayerState::Playing)
    {
        std::cerr << "Expected Playing after resume\n";
        controller.stop();
        return false;
    }

    if(!controller.stop())
    {
        std::cerr << "Controller stop failed\n";
        return false;
    }

    return controller.snapshot().state == PlayerState::Stopped;
}

bool test_repeated_stop()
{
    PlayerController controller;

    if(!controller.open(kMediaPath))
    {
        return false;
    }

    if(!controller.stop())
    {
        return false;
    }

    if(!controller.stop())
    {
        std::cerr << "Repeated stop failed\n";
        return false;
    }

    return controller.snapshot().state == PlayerState::Stopped;
}

bool test_invalid_seek()
{
    PlayerController controller;

    if(!controller.open(kMediaPath))
    {
        return false;
    }

    if(controller.seek(-1.0))
    {
        std::cerr << "Negative seek unexpectedly succeeded\n";
        controller.stop();
        return false;
    }

    if(!controller.stop())
    {
        return false;
    }

    return !controller.seek(5.0);
}

bool test_snapshot_values()
{
    PlayerController controller;

    if(!controller.open(kMediaPath))
    {
        return false;
    }

    const auto snapshot = controller.snapshot();

    
    const bool valid =
        snapshot.state == PlayerState::Playing &&
        std::isfinite(snapshot.position_seconds) &&
        snapshot.position_seconds >= 0.0 &&
        snapshot.duration_known &&
        std::isfinite(snapshot.duration_seconds) &&
        snapshot.duration_seconds > 0.0;

    if(!valid)
    {
        std::cerr
            << "Snapshot validation failed:"
            << " state=" << static_cast<int>(snapshot.state)
            << " position=" << snapshot.position_seconds
            << " duration_known=" << snapshot.duration_known
            << " duration=" << snapshot.duration_seconds
            << '\n';
    }


    if(!controller.stop())
    {
        return false;
    }

    return valid;
}

bool test_natural_eof()
{
    PlayerController controller;

    if(!controller.open(kMediaPath))
    {
        std::cerr << "Natural EOF: open failed\n";
        return false;
    }

    const auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::seconds(15);

    while(std::chrono::steady_clock::now() < deadline)
    {
        const auto state = controller.snapshot().state;

        if(state == PlayerState::Completed)
        {
            return true;
        }

        if(state == PlayerState::Error ||
           state == PlayerState::Stopped)
        {
            std::cerr << "Natural EOF: unexpected final state\n";
            return false;
        }

        std::this_thread::sleep_for(
            std::chrono::milliseconds(10));
    }

    std::cerr << "Natural EOF: timeout\n";
    controller.stop();
    return false;
}

bool test_immediate_stop()
{
    constexpr int kIterations = 10;

    for(int i = 0; i < kIterations; ++i)
    {
        PlayerController controller;

        if(!controller.open(kMediaPath))
        {
            std::cerr << "Immediate stop: open failed\n";
            return false;
        }

        // 不 sleep，立即提交 Stop。
        if(!controller.stop())
        {
            std::cerr << "Immediate stop: stop failed\n";
            return false;
        }

        if(controller.snapshot().state != PlayerState::Stopped)
        {
            std::cerr << "Immediate stop: expected Stopped\n";
            return false;
        }

        if(!controller.stop())
        {
            std::cerr << "Immediate stop: repeated Stop failed\n";
            return false;
        }
    }

    return true;
}

bool test_reopen_after_completed()
{
    PlayerController controller;

    if(!controller.open(kMediaPath))
    {
        return false;
    }

    const auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::seconds(15);

    while(controller.snapshot().state != PlayerState::Completed)
    {
        if(std::chrono::steady_clock::now() >= deadline)
        {
            std::cerr << "Reopen: first playback timeout\n";
            controller.stop();
            return false;
        }

        if(controller.snapshot().state == PlayerState::Error)
        {
            std::cerr << "Reopen: first playback failed\n";
            return false;
        }

        std::this_thread::sleep_for(
            std::chrono::milliseconds(10));
    }

    if(!controller.open(kMediaPath))
    {
        std::cerr << "Reopen: second open failed\n";
        return false;
    }

    if(controller.snapshot().state != PlayerState::Playing)
    {
        std::cerr << "Reopen: expected Playing\n";
        controller.stop();
        return false;
    }

    return controller.stop();
}


}

int main()
{
    if(!test_initial_snapshot() ||
       !test_commands_without_session() ||
       !test_invalid_open() ||
       !test_open_pause_resume_stop() ||
       !test_repeated_stop() ||
       !test_invalid_seek() ||
       !test_snapshot_values() || 
       !test_natural_eof() || 
       !test_immediate_stop() || 
       !test_reopen_after_completed() || 
       !test_runtime_error_then_reopen())
    {
        return 1;
    }

    std::cout << "PlayerController checks passed\n";
    return 0;
}
