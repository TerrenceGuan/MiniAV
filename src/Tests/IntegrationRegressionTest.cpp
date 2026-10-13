#include "Pipeline/MediaPipeline.h"

#include <chrono>
#include <iostream>
#include <thread>

namespace
{

using namespace std::chrono_literals;

constexpr const char* kTestMediaPath = "samples/BeatTest.mp4";

bool prepare_pipeline(MediaPipeline& pipeline, const char* test_name)
{
    if(!pipeline.open(kTestMediaPath))
    {
        std::cerr << test_name << ": open failed\n";
        return false;
    }

    if(pipeline.state() != PlayerState::Opened)
    {
        std::cerr << test_name << ": expected Opened after open\n";
        return false;
    }

    if(!pipeline.prepare_decoder())
    {
        std::cerr << test_name << ": prepare_decoder failed\n";
        return false;
    }

    if(pipeline.state() != PlayerState::Ready)
    {
        std::cerr << test_name << ": expected Ready after prepare\n";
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

    const auto deadline =
        std::chrono::steady_clock::now() + timeout;

    while(pipeline.state() == PlayerState::Seeking)
    {
        if(std::chrono::steady_clock::now() >= deadline)
        {
            std::cerr
                << test_name
                << ": timeout waiting for seek\n";

            pipeline.stop();
            return false;
        }

        std::this_thread::sleep_for(1ms);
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

    std::cout << "[ RUN      ] " << kName << '\n';

    MediaPipeline pipeline;

    if(!prepare_pipeline(pipeline, kName))
    {
        return false;
    }

    if(!pipeline.start())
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

    std::cout << "[       OK ] " << kName << '\n';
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

    std::cout << "[ RUN      ] " << kName << '\n';

    MediaPipeline pipeline;

    if(!prepare_pipeline(pipeline, kName))
    {
        return false;
    }

    if(!pipeline.start())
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

    std::cout << "[       OK ] " << kName << '\n';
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

    std::cout << "[ RUN      ] " << kName << '\n';

    MediaPipeline pipeline;

    if(!prepare_pipeline(pipeline, kName))
    {
        return false;
    }

    if(!pipeline.start())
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

    std::cout << "[       OK ] " << kName << '\n';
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

    std::cout << "[ RUN      ] " << kName << '\n';

    MediaPipeline pipeline;

    if(!prepare_pipeline(pipeline, kName))
    {
        return false;
    }

    if(!pipeline.start())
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

    std::cout << "[       OK ] " << kName << '\n';
    return true;
}

/*
 * 正常 Playing 状态主动 Stop。
 */
bool test_stop_while_playing()
{
    constexpr const char* kName =
        "stop while playing";

    std::cout << "[ RUN      ] " << kName << '\n';

    MediaPipeline pipeline;

    if(!prepare_pipeline(pipeline, kName))
    {
        return false;
    }

    if(!pipeline.start())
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

    std::cout << "[       OK ] " << kName << '\n';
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

    std::cout << "[ RUN      ] " << kName << '\n';

    MediaPipeline pipeline;

    if(!prepare_pipeline(pipeline, kName))
    {
        return false;
    }

    if(!pipeline.start())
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

    std::cout << "[       OK ] " << kName << '\n';
    return true;
}

} // namespace

int main()
{
    if(!test_normal_playback_reaches_eof() ||
       !test_seek_then_reaches_eof() ||
       !test_paused_seek_resume_reaches_eof() ||
       !test_rapid_seek_then_reaches_eof() ||
       !test_stop_while_playing() ||
       !test_stop_while_paused())
    {
        std::cerr << "Integration regression tests failed\n";
        return 1;
    }

    std::cout << "Integration regression tests passed\n";

    return 0;
}
