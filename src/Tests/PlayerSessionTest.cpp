
#include "Tests/AsyncControllerHarness.h"
#include "Pipeline/MediaPipeline.h"
#include "Tests/Support/TestOutputs.h"
#include "Tests/Support/TestPipeline.h"
#include "Tests/Support/TestRunner.h"
#include "Tests/Support/TestWait.h"

#include <cmath>
#include <memory>
#include <iostream>
#include <chrono>
#include <limits>
#include <thread>

namespace
{
constexpr const char* kMediaPath = "samples/BeatTest.mp4";

// Scope: user-visible session lifecycle, snapshots, media metadata and
// settings that survive session replacement. Async queue behavior is covered
// by AsyncPlayerControllerTest.


bool test_runtime_error_then_reopen()
{
    int session_count = 0;

    SynchronousControllerHarness controller(
        [&session_count]() -> std::unique_ptr<MediaPipeline>
        {
            ++session_count;

            return std::make_unique<MediaPipeline>(
                std::make_unique<miniav::test::TestAudioOutput>(),
                std::make_unique<miniav::test::TestVideoOutput>(
                    miniav::test::TestVideoOutputOptions{
                        false,
                        session_count == 1}));
        });

    // 第一会话：注入视频输出故障。
    if(!controller.open(kMediaPath))
    {
        std::cerr << "Runtime recovery: first open failed\n";
        return false;
    }

    const bool reached_terminal_state = miniav::test::wait_until(
        [&controller]()
        {
            const PlayerState state = controller.snapshot().state;
            return state == PlayerState::Error ||
                   state == PlayerState::Completed ||
                   state == PlayerState::Stopped;
        },
        std::chrono::seconds(5),
        std::chrono::milliseconds(5));

    const PlayerSnapshot error_snapshot = controller.snapshot();

    if(!reached_terminal_state ||
       error_snapshot.state != PlayerState::Error)
    {
        std::cerr << "Runtime recovery: error timeout\n";
        return false;
    }

    if(error_snapshot.error_message.empty())
    {
        std::cerr << "Runtime error has no message\n";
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
    SynchronousControllerHarness controller(
        miniav::test::make_test_pipeline_factory());
    const auto snapshot = controller.snapshot();

    return snapshot.state == PlayerState::Idle &&
           snapshot.position_seconds == 0.0 &&
           !snapshot.duration_seconds.has_value() &&
           snapshot.error_message.empty();
}

bool test_commands_without_session()
{
    SynchronousControllerHarness controller(
        miniav::test::make_test_pipeline_factory());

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
    SynchronousControllerHarness controller(
        miniav::test::make_test_pipeline_factory());

    if(controller.open(""))
    {
        return false;
    }

    auto snapshot = controller.snapshot();

    // Async command validation rejects an empty path before it enters the
    // worker queue, so the playback session remains untouched.
    if(snapshot.state != PlayerState::Idle ||
       !snapshot.error_message.empty())
    {
        std::cerr << "Empty path changed session state\n";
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
    SynchronousControllerHarness controller(
        miniav::test::make_test_pipeline_factory());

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
    SynchronousControllerHarness controller(
        miniav::test::make_test_pipeline_factory());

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
    SynchronousControllerHarness controller(
        miniav::test::make_test_pipeline_factory());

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
    SynchronousControllerHarness controller(
        miniav::test::make_test_pipeline_factory());

    if(!controller.open(kMediaPath))
    {
        return false;
    }

    const auto snapshot = controller.snapshot();

    const bool valid =
        snapshot.state == PlayerState::Playing &&
        std::isfinite(snapshot.position_seconds) &&
        snapshot.position_seconds >= 0.0 &&
        snapshot.duration_seconds.has_value() &&
        std::isfinite(*snapshot.duration_seconds) &&
        *snapshot.duration_seconds > 0.0;

    if(!valid)
    {
        std::cerr
            << "Snapshot validation failed:"
            << " state=" << static_cast<int>(snapshot.state)
            << " position=" << snapshot.position_seconds
            << " duration_known=" << snapshot.duration_seconds.has_value()
            << " duration=" << snapshot.duration_seconds.value_or(0.0)
            << '\n';
    }

    if(!controller.stop())
    {
        return false;
    }

    return valid;
}

bool test_paused_position_freezes_and_resumes()
{
    SynchronousControllerHarness controller(
        []()
        {
            miniav::test::TestAudioOutputOptions options;
            options.playback_rate = 1.0;
            return std::make_unique<MediaPipeline>(
                std::make_unique<miniav::test::TestAudioOutput>(options),
                std::make_unique<miniav::test::TestVideoOutput>());
        });

    if(!controller.open(kMediaPath))
    {
        return false;
    }

    if(!miniav::test::wait_until(
           [&controller]()
           {
               return controller.snapshot().position_seconds > 0.05;
           },
           std::chrono::seconds(2),
           std::chrono::milliseconds(10)) ||
       !controller.pause())
    {
        controller.stop();
        return false;
    }

    const double paused_position = controller.snapshot().position_seconds;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const double still_paused_position = controller.snapshot().position_seconds;

    if(std::abs(still_paused_position - paused_position) > 0.03)
    {
        std::cerr << "Paused playback position continued advancing\n";
        controller.stop();
        return false;
    }

    if(!controller.resume())
    {
        controller.stop();
        return false;
    }

    const bool advanced = miniav::test::wait_until(
        [&controller, still_paused_position]()
        {
            return controller.snapshot().position_seconds >
                   still_paused_position + 0.05;
        },
        std::chrono::seconds(2),
        std::chrono::milliseconds(10));

    return controller.stop() && advanced;
}

bool test_natural_eof()
{
    SynchronousControllerHarness controller(
        miniav::test::make_test_pipeline_factory());

    if(!controller.open(kMediaPath))
    {
        std::cerr << "Natural EOF: open failed\n";
        return false;
    }

    if(!controller.seek(38.0))
    {
        std::cerr << "Natural EOF: near-end seek failed\n";
        controller.stop();
        return false;
    }

    const bool reached_terminal_state = miniav::test::wait_until(
        [&controller]()
    {
        const PlayerState state = controller.snapshot().state;
        return state == PlayerState::Completed ||
               state == PlayerState::Error ||
               state == PlayerState::Stopped;
    },
        std::chrono::seconds(15),
        std::chrono::milliseconds(10));

    if(!reached_terminal_state)
    {
        std::cerr << "Natural EOF: timeout\n";
        controller.stop();
        return false;
    }

    if(controller.snapshot().state != PlayerState::Completed)
    {
        std::cerr << "Natural EOF: unexpected final state\n";
        return false;
    }

    return true;
}

bool test_immediate_stop()
{
    constexpr int kIterations = 10;

    for(int i = 0; i < kIterations; ++i)
    {
        SynchronousControllerHarness controller(
            miniav::test::make_test_pipeline_factory());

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
    SynchronousControllerHarness controller(
        miniav::test::make_test_pipeline_factory());

    if(!controller.open(kMediaPath))
    {
        return false;
    }

    if(!controller.seek(38.0))
    {
        std::cerr << "Reopen: near-end seek failed\n";
        controller.stop();
        return false;
    }

    const bool reached_terminal_state = miniav::test::wait_until(
        [&controller]()
    {
        const PlayerState state = controller.snapshot().state;
        return state == PlayerState::Completed ||
               state == PlayerState::Error;
    },
        std::chrono::seconds(15),
        std::chrono::milliseconds(10));

    if(!reached_terminal_state)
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



bool test_media_info_lifecycle()
{
    SynchronousControllerHarness controller(
        miniav::test::make_test_pipeline_factory());

    // 1. 初始状态：不存在有效媒体信息。
    const auto initial = controller.snapshot();

    if(initial.media_info.has_video ||
       initial.media_info.has_audio)
    {
        std::cerr << "MediaInfo: initial state not empty\n";
        return false;
    }

    // 2. 成功打开媒体 A。
    if(!controller.open(kMediaPath))
    {
        std::cerr << "MediaInfo: first Open failed\n";
        return false;
    }

    const auto opened = controller.snapshot();
    const auto& info = opened.media_info;

    if(!info.has_video && !info.has_audio)
    {
        std::cerr << "MediaInfo: missing stream information\n";
        controller.stop();
        return false;
    }

    if(info.has_video &&
       (info.video_codec.empty() ||
        info.video_width <= 0 ||
        info.video_height <= 0))
    {
        std::cerr << "MediaInfo: invalid video metadata\n";
        controller.stop();
        return false;
    }

    if(info.has_audio &&
       (info.audio_codec.empty() ||
        info.audio_sample_rate <= 0 ||
        info.audio_channels <= 0))
    {
        std::cerr << "MediaInfo: invalid audio metadata\n";
        controller.stop();
        return false;
    }

    // 保留信息副本，之后检查生命周期。
    const MediaInfo saved_info = info;

    // 3. Stop 不销毁 Pipeline，信息应继续保留。
    if(!controller.stop())
    {
        std::cerr << "MediaInfo: Stop failed\n";
        return false;
    }

    const auto stopped = controller.snapshot();

    if(stopped.state != PlayerState::Stopped ||
       (!stopped.media_info.has_video && !stopped.media_info.has_audio) ||
       stopped.media_info.video_codec != saved_info.video_codec ||
       stopped.media_info.audio_codec != saved_info.audio_codec ||
       stopped.media_info.video_width != saved_info.video_width ||
       stopped.media_info.video_height != saved_info.video_height ||
       stopped.media_info.audio_sample_rate !=
           saved_info.audio_sample_rate ||
       stopped.media_info.audio_channels !=
           saved_info.audio_channels)
    {
        std::cerr << "MediaInfo: changed after Stop\n";
        return false;
    }

    // 4. 打开不存在的 B：必须释放 A 的会话。
    if(controller.open(
           "nonexistent_media_info_r5_test.mp4"))
    {
        std::cerr << "MediaInfo: missing file unexpectedly opened\n";
        controller.stop();
        return false;
    }

    const auto failed = controller.snapshot();

    if(failed.state != PlayerState::Error ||
       failed.error_message.empty() ||
       failed.media_info.has_video ||
       failed.media_info.has_audio)
    {
        std::cerr << "MediaInfo: stale data after failed Open\n";
        return false;
    }

    // 5. 错误恢复：重新打开正常媒体 A。
    if(!controller.open(kMediaPath))
    {
        std::cerr << "MediaInfo: recovery Open failed\n";
        return false;
    }

    const auto recovered = controller.snapshot();

    if(recovered.state != PlayerState::Playing ||
       (!recovered.media_info.has_video && !recovered.media_info.has_audio) ||
       !recovered.error_message.empty() ||
       recovered.media_info.video_codec !=
           saved_info.video_codec ||
       recovered.media_info.audio_codec !=
           saved_info.audio_codec)
    {
        std::cerr << "MediaInfo: recovery snapshot invalid\n";
        controller.stop();
        return false;
    }

    if(!controller.stop())
    {
        std::cerr << "MediaInfo: final Stop failed\n";
        return false;
    }

    std::cout << "MediaInfo lifecycle passed\n";
    return true;
}


bool test_volume_mute_across_sessions()
{
    SynchronousControllerHarness controller(
        miniav::test::make_test_pipeline_factory());

    const auto initial = controller.snapshot();

    // 1. 初始状态。
    if(initial.volume != 1.0 || initial.muted)
    {
        std::cerr << "Volume: invalid initial state\n";
        return false;
    }

    // 2. 尚未 Open，也允许设置音量和静音。
    if(!controller.set_volume(0.5))
    {
        std::cerr << "Volume: initial set failed\n";
        return false;
    }

    controller.set_muted(true);

    const auto configured = controller.snapshot();

    if(configured.volume != 0.5 || !configured.muted)
    {
        std::cerr << "Volume: initial settings not saved\n";
        return false;
    }

    // 3. 第一次 Open：检查状态传入新会话。
    if(!controller.open(kMediaPath))
    {
        std::cerr << "Volume: first Open failed\n";
        return false;
    }

    auto snapshot = controller.snapshot();

    if(snapshot.volume != 0.5 || !snapshot.muted)
    {
        std::cerr << "Volume: settings lost after Open\n";
        controller.stop();
        return false;
    }

    // 4. Stop 后，Controller 必须保留设置。
    if(!controller.stop())
    {
        std::cerr << "Volume: first Stop failed\n";
        return false;
    }

    snapshot = controller.snapshot();

    if(snapshot.volume != 0.5 || !snapshot.muted)
    {
        std::cerr << "Volume: settings lost after Stop\n";
        return false;
    }

    // 5. 再次 Open，新的 Pipeline 仍应使用旧设置。
    if(!controller.open(kMediaPath))
    {
        std::cerr << "Volume: second Open failed\n";
        return false;
    }

    snapshot = controller.snapshot();

    if(snapshot.volume != 0.5 || !snapshot.muted)
    {
        std::cerr << "Volume: settings lost after reopen\n";
        controller.stop();
        return false;
    }

    // 6. 取消静音不能改变原来的音量。
    controller.set_muted(false);

    snapshot = controller.snapshot();

    if(snapshot.volume != 0.5 || snapshot.muted)
    {
        std::cerr << "Volume: unmute did not preserve volume\n";
        controller.stop();
        return false;
    }

    // 7. 非法 Volume 必须被拒绝，旧值不能变化。
    if(controller.set_volume(-0.1) ||
       controller.set_volume(1.1) ||
       controller.set_volume(
           std::numeric_limits<double>::quiet_NaN()) ||
       controller.set_volume(
           std::numeric_limits<double>::infinity()))
    {
        std::cerr << "Volume: invalid value accepted\n";
        controller.stop();
        return false;
    }

    snapshot = controller.snapshot();

    if(snapshot.volume != 0.5 || snapshot.muted)
    {
        std::cerr << "Volume: invalid value changed settings\n";
        controller.stop();
        return false;
    }

    // 8. Open 不存在的媒体失败，但用户设置应保留。
    if(controller.open(
           "nonexistent_volume_r5_test.mp4"))
    {
        std::cerr << "Volume: invalid media unexpectedly opened\n";
        controller.stop();
        return false;
    }

    snapshot = controller.snapshot();

    if(snapshot.state != PlayerState::Error ||
       snapshot.volume != 0.5 ||
       snapshot.muted)
    {
        std::cerr << "Volume: state lost after failed Open\n";
        return false;
    }

    // 9. 错误恢复后，仍然保留用户设置。
    if(!controller.open(kMediaPath))
    {
        std::cerr << "Volume: recovery Open failed\n";
        return false;
    }

    snapshot = controller.snapshot();

    if(snapshot.state != PlayerState::Playing ||
       snapshot.volume != 0.5 ||
       snapshot.muted ||
       !snapshot.error_message.empty())
    {
        std::cerr << "Volume: recovery snapshot invalid\n";
        controller.stop();
        return false;
    }

    if(!controller.stop())
    {
        std::cerr << "Volume: final Stop failed\n";
        return false;
    }

    std::cout << "Volume/Mute session test passed\n";
    return true;
}

}

int main()
{
    const miniav::test::TestCase tests[] = {
        {"initial snapshot", test_initial_snapshot},
        {"commands without session", test_commands_without_session},
        {"invalid open", test_invalid_open},
        {"open pause resume stop", test_open_pause_resume_stop},
        {"repeated stop", test_repeated_stop},
        {"invalid seek", test_invalid_seek},
        {"snapshot values", test_snapshot_values},
        {"paused position freezes and resumes", test_paused_position_freezes_and_resumes},
        {"natural EOF", test_natural_eof},
        {"immediate stop", test_immediate_stop},
        {"reopen after completed", test_reopen_after_completed},
        {"runtime error then reopen", test_runtime_error_then_reopen},
        {"media info lifecycle", test_media_info_lifecycle},
        {"volume and mute across sessions", test_volume_mute_across_sessions}
    };

    return miniav::test::run_test_cases("player session", tests);
}
