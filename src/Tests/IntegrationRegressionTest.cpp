#include "Pipeline/MediaPipeline.h"
#include "Tests/Support/TestRunner.h"
#include "Tests/Support/TestWait.h"

#include <chrono>
#include <iostream>
#include <thread>

namespace
{

using namespace std::chrono_literals;

constexpr const char* kTestMediaPath = "samples/BeatTest.mp4";

// Scope: real decoder and SDL output regression paths. State-table and
// command-queue edge cases are covered by the narrower suites.

bool start_pipeline(MediaPipeline& pipeline, const char* test_name)
{
    if(!pipeline.start(kTestMediaPath))
    {
        std::cerr << test_name << ": start failed\n";
        return false;
    }

    if(pipeline.state() != PlayerState::Playing)
    {
        std::cerr << test_name << ": expected Playing after start\n";
        return false;
    }

    return true;
}

bool expect_completed(
    const MediaPipeline& pipeline,
    const char* test_name)
{
    if(pipeline.state() != PlayerState::Completed)
    {
        std::cerr
            << test_name
            << ": expected PlayerState::Completed\n";
        return false;
    }

    if(pipeline.exit_reason() != PipelineExitReason::Completed)
    {
        std::cerr
            << test_name
            << ": expected PipelineExitReason::Completed\n";
        return false;
    }

    if(!pipeline.error_message().empty())
    {
        std::cerr
            << test_name
            << ": unexpected pipeline error: "
            << pipeline.error_message()
            << '\n';
        return false;
    }

    return true;
}

bool expect_stopped(
    const MediaPipeline& pipeline,
    const char* test_name)
{
    if(pipeline.state() != PlayerState::Stopped)
    {
        std::cerr
            << test_name
            << ": expected PlayerState::Stopped\n";
        return false;
    }

    if(pipeline.exit_reason() != PipelineExitReason::Stopped)
    {
        std::cerr
            << test_name
            << ": expected PipelineExitReason::Stopped\n";
        return false;
    }

    return true;
}

bool wait_for_seek_to_finish(
    MediaPipeline& pipeline,
    PlayerState expected_state,
    const char* test_name)
{
    constexpr auto timeout = 3s;

    if(!miniav::test::wait_until(
           [&pipeline]()
           {
               return pipeline.state() != PlayerState::Seeking;
           },
           timeout,
           1ms))
    {
        std::cerr
            << test_name
            << ": timeout waiting for seek\n";

        pipeline.stop();
        return false;
    }

    if(pipeline.state() != expected_state)
    {
        std::cerr
            << test_name
            << ": unexpected state after seek\n";

        pipeline.stop();
        return false;
    }

    return true;
}

/*
 * 回归基线：
 *
 * 不进行 pause / seek / stop，
 * 完整播放 BeatTest.mp4 到 EOF。
 *
 * 这是唯一故意从头完整播放约 40 秒的测试。
 */
bool test_normal_playback_reaches_eof()
{
    constexpr const char* kName =
        "normal playback reaches EOF";


    MediaPipeline pipeline;

    if(!start_pipeline(pipeline, kName))
    {
        std::cerr << kName << ": start failed\n";
        return false;
    }

    if(!pipeline.wait())
    {
        std::cerr
            << kName
            << ": wait failed: "
            << pipeline.error_message()
            << '\n';
        return false;
    }

    if(!expect_completed(pipeline, kName))
    {
        return false;
    }

    return true;
}

/*
 * Seek 后继续播放到 EOF。
 *
 * BeatTest.mp4 约 40.05 秒，
 * seek 到 38 秒可以减少测试运行时间。
 */
bool test_seek_then_reaches_eof()
{
    constexpr const char* kName =
        "seek then reaches EOF";


    MediaPipeline pipeline;

    if(!start_pipeline(pipeline, kName))
    {
        std::cerr << kName << ": start failed\n";
        return false;
    }

    /*
     * 给各 worker 一个很短的启动窗口。
     * 这里不是依赖精确时间，只是让测试真正经过一次正常播放阶段。
     */
    std::this_thread::sleep_for(100ms);

    if(!pipeline.seek(38.0))
    {
        std::cerr << kName << ": seek failed\n";
        pipeline.stop();
        return false;
    }

    if(!wait_for_seek_to_finish(
           pipeline,
           PlayerState::Playing,
           kName))
    {
        return false;
    }

    if(!pipeline.wait())
    {
        std::cerr
            << kName
            << ": wait failed: "
            << pipeline.error_message()
            << '\n';
        return false;
    }

    if(!expect_completed(pipeline, kName))
    {
        return false;
    }

    return true;
}

/*
 * Playing -> Paused -> Seeking -> Paused
 *         -> Playing -> Completed
 *
 * 同时验证 pause、paused seek、resume 与 EOF 可以组合工作。
 */
bool test_paused_seek_resume_reaches_eof()
{
    constexpr const char* kName =
        "paused seek resume reaches EOF";


    MediaPipeline pipeline;

    if(!start_pipeline(pipeline, kName))
    {
        std::cerr << kName << ": start failed\n";
        return false;
    }

    std::this_thread::sleep_for(100ms);

    if(!pipeline.pause())
    {
        std::cerr << kName << ": pause failed\n";
        pipeline.stop();
        return false;
    }

    if(pipeline.state() != PlayerState::Paused)
    {
        std::cerr << kName << ": expected Paused\n";
        pipeline.stop();
        return false;
    }

    /*
     * 确保暂停不是刚进入就立刻离开。
     */
    std::this_thread::sleep_for(100ms);

    if(pipeline.state() != PlayerState::Paused)
    {
        std::cerr
            << kName
            << ": state changed while paused\n";
        pipeline.stop();
        return false;
    }

    if(!pipeline.seek(38.0))
    {
        std::cerr
            << kName
            << ": seek while paused failed\n";
        pipeline.stop();
        return false;
    }

    if(!wait_for_seek_to_finish(
           pipeline,
           PlayerState::Paused,
           kName))
    {
        return false;
    }

    /*
     * Seek 完以后仍然必须保持暂停。
     */
    std::this_thread::sleep_for(100ms);

    if(pipeline.state() != PlayerState::Paused)
    {
        std::cerr
            << kName
            << ": paused state was not preserved after seek\n";
        pipeline.stop();
        return false;
    }

    if(!pipeline.resume())
    {
        std::cerr << kName << ": resume failed\n";
        pipeline.stop();
        return false;
    }

    if(pipeline.state() != PlayerState::Playing)
    {
        std::cerr
            << kName
            << ": expected Playing after resume\n";
        pipeline.stop();
        return false;
    }

    if(!pipeline.wait())
    {
        std::cerr
            << kName
            << ": wait failed: "
            << pipeline.error_message()
            << '\n';
        return false;
    }

    if(!expect_completed(pipeline, kName))
    {
        return false;
    }

    return true;
}

/*
 * 快速连续 Seek 后仍能继续到 EOF。
 *
 * 这里关心的不是每一个中间位置都必须被执行，
 * 而是连续更新 seek target 后 Pipeline 不死锁、不出错，
 * 最后能够稳定进入新时间线并播放完成。
 */
bool test_rapid_seek_then_reaches_eof()
{
    constexpr const char* kName =
        "rapid seek then reaches EOF";


    MediaPipeline pipeline;

    if(!start_pipeline(pipeline, kName))
    {
        std::cerr << kName << ": start failed\n";
        return false;
    }

    std::this_thread::sleep_for(100ms);

    if(!pipeline.seek(33.0) ||
       !pipeline.seek(36.0) ||
       !pipeline.seek(38.0))
    {
        std::cerr
            << kName
            << ": rapid seek request failed\n";

        pipeline.stop();
        return false;
    }

    if(!wait_for_seek_to_finish(
           pipeline,
           PlayerState::Playing,
           kName))
    {
        return false;
    }

    if(!pipeline.wait())
    {
        std::cerr
            << kName
            << ": wait failed: "
            << pipeline.error_message()
            << '\n';
        return false;
    }

    if(!expect_completed(pipeline, kName))
    {
        return false;
    }

    return true;
}

/*
 * 正常 Playing 状态主动 Stop。
 */
bool test_stop_while_playing()
{
    constexpr const char* kName =
        "stop while playing";


    MediaPipeline pipeline;

    if(!start_pipeline(pipeline, kName))
    {
        std::cerr << kName << ": start failed\n";
        return false;
    }

    std::this_thread::sleep_for(100ms);

    if(!pipeline.stop())
    {
        std::cerr
            << kName
            << ": stop failed: "
            << pipeline.error_message()
            << '\n';
        return false;
    }

    if(!expect_stopped(pipeline, kName))
    {
        return false;
    }

    return true;
}

/*
 * Paused 状态主动 Stop。
 *
 * 用于验证暂停条件变量中的 Render worker
 * 可以被 request_cancel() 正常唤醒并退出。
 */
bool test_stop_while_paused()
{
    constexpr const char* kName =
        "stop while paused";


    MediaPipeline pipeline;

    if(!start_pipeline(pipeline, kName))
    {
        std::cerr << kName << ": start failed\n";
        return false;
    }

    std::this_thread::sleep_for(100ms);

    if(!pipeline.pause())
    {
        std::cerr << kName << ": pause failed\n";
        pipeline.stop();
        return false;
    }

    if(pipeline.state() != PlayerState::Paused)
    {
        std::cerr << kName << ": expected Paused\n";
        pipeline.stop();
        return false;
    }

    if(!pipeline.stop())
    {
        std::cerr
            << kName
            << ": stop failed: "
            << pipeline.error_message()
            << '\n';
        return false;
    }

    if(!expect_stopped(pipeline, kName))
    {
        return false;
    }

    return true;
}

} // namespace

int main()
{
    const miniav::test::TestCase tests[] = {
        {"normal playback reaches EOF", test_normal_playback_reaches_eof},
        {"seek then reaches EOF", test_seek_then_reaches_eof},
        {"paused seek resume reaches EOF", test_paused_seek_resume_reaches_eof},
        {"rapid seek then reaches EOF", test_rapid_seek_then_reaches_eof},
        {"stop while playing", test_stop_while_playing},
        {"stop while paused", test_stop_while_paused}
    };

    return miniav::test::run_test_cases("integration regression", tests);
}
