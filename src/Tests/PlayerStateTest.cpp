#include "Pipeline/MediaPipeline.h"
#include "Tests/Support/TestOutputs.h"
#include "Tests/Support/TestPipeline.h"
#include "Tests/Support/TestRunner.h"
#include "Tests/Support/TestWait.h"

#include <atomic>
#include <iostream>
#include <chrono>
#include <limits>
#include <string>
#include <thread>

constexpr const char* kTestMediaPath = "samples/BeatTest.mp4";

// Scope: MediaPipeline state transitions and terminal error precedence.
// Controller command scheduling is covered by the controller test suites.

bool start_pipeline(MediaPipeline& pipeline)
{
    if(!pipeline.start(kTestMediaPath))
    {
        std::cerr << "start pipeline: start failed\n";
        return false;
    }

    if(pipeline.state() != PlayerState::Playing)
    {
        std::cerr << "start pipeline: expected Playing after start\n";
        return false;
    }

    return true;
}

namespace
{
    bool test_player_state_names()
    {
        struct StateName
        {
            PlayerState state;
            const char* name;
        };

        constexpr StateName expected[] = {
            {PlayerState::Idle, "Idle"},
            {PlayerState::Playing, "Playing"},
            {PlayerState::Paused, "Paused"},
            {PlayerState::Seeking, "Seeking"},
            {PlayerState::Stopping, "Stopping"},
            {PlayerState::Stopped, "Stopped"},
            {PlayerState::Completed, "Completed"},
            {PlayerState::Error, "Error"}
        };

        for(const StateName& item : expected)
        {
            if(std::string(player_state_name(item.state)) != item.name)
            {
                std::cerr << "state name: unexpected mapping\n";
                return false;
            }
        }

        return std::string(player_state_name(static_cast<PlayerState>(-1))) ==
               "Unknown";
    }

    bool expect_state(const MediaPipeline& pipeline, PlayerState expected, const char* test_name)
    {
        if(pipeline.state() != expected)
        {
            std::cerr << test_name << ": unexpected player state\n";

            return false;
        }

        return true;
    }

    bool test_initial_state_is_idle()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        return expect_state(pipeline, PlayerState::Idle, "initial state");
    }

    bool test_empty_path_transitions_to_error()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        if(pipeline.start(""))
        {
            std::cerr << "empty path: start unexpectedly succeeded\n";

            return false;
        }

        return expect_state(pipeline, PlayerState::Error, "empty path");
    }

    bool test_wait_before_start_fails()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        if(pipeline.wait())
        {
            std::cerr << "wait before start: wait unexpectedly succeeded\n";

            return false;
        }

        return expect_state(pipeline, PlayerState::Idle, "wait before start");
    }
    bool test_start_transitions_to_playing()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        if(!start_pipeline(pipeline))
        {
            return false;
        }

        if(!expect_state(
            pipeline,
            PlayerState::Playing,
            "start transition"))
        {
            pipeline.stop();
            return false;
        }

        if(!pipeline.stop())
        {
            std::cerr << "start transition: cleanup stop failed\n";
            return false;
        }

        return true;
    }
    bool test_repeated_start_fails()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        if(!start_pipeline(pipeline))
        {
            return false;
        }

        if(pipeline.start(kTestMediaPath))
        {
            std::cerr << "repeated start: second start unexpectedly succeeded\n";
            pipeline.stop();
            return false;
        }

        if(!expect_state(
            pipeline,
            PlayerState::Playing,
            "repeated start"))
        {
            pipeline.stop();
            return false;
        }

        return pipeline.stop();
    }
    bool test_stop_transitions_to_stopped()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        if(!start_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.stop())
        {
            std::cerr << "stop transition: stop failed\n";
            return false;
        }

        return expect_state(
            pipeline,
            PlayerState::Stopped,
            "stop transition");
    }
    bool test_repeated_stop_succeeds()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        if(!start_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.stop())
        {
            return false;
        }

        if(!pipeline.stop())
        {
            std::cerr << "repeated stop: second stop failed\n";
            return false;
        }

        return expect_state(
            pipeline,
            PlayerState::Stopped,
            "repeated stop");
    }

    bool test_wait_transitions_to_completed()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        if(!start_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.seek(38.0))
        {
            std::cerr << "wait transition: near-end seek failed\n";
            pipeline.stop();
            return false;
        }

        if(!pipeline.wait())
        {
            std::cerr << "wait transition: wait failed\n";
            return false;
        }

        return expect_state(
            pipeline,
            PlayerState::Completed,
            "wait transition");
    }

    bool test_stop_while_waiting_ends_stopped()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        if(!start_pipeline(pipeline))
        {
            return false;
        }

        std::atomic<bool> wait_result{false};

        std::thread waiter(
            [&]()
            {
                wait_result.store(pipeline.wait());
            });

        // 给 wait() 一个进入 join_threads() 的机会。
        std::this_thread::sleep_for(
            std::chrono::milliseconds(50));

        const bool stop_result = pipeline.stop();

        waiter.join();

        if(!stop_result)
        {
            std::cerr << "stop while waiting: stop failed\n";
            return false;
        }

        if(!wait_result.load())
        {
            std::cerr << "stop while waiting: wait failed\n";
            return false;
        }

        return expect_state(
            pipeline,
            PlayerState::Stopped,
            "stop while waiting");
    }
    bool test_pause_resume_transitions()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        if(!start_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.pause())
        {
            std::cerr << "pause resume: pause failed\n";
            pipeline.stop();
            return false;
        }

        if(!expect_state(
            pipeline,
            PlayerState::Paused,
            "pause transition"))
        {
            pipeline.stop();
            return false;
        }

        if(!pipeline.resume())
        {
            std::cerr << "pause resume: resume failed\n";
            pipeline.stop();
            return false;
        }

        if(!expect_state(
            pipeline,
            PlayerState::Playing,
            "resume transition"))
        {
            pipeline.stop();
            return false;
        }

        return pipeline.stop();
    }
    bool test_repeated_pause_fails()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        if(!start_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.pause())
        {
            std::cerr << "repeated pause: first pause failed\n";
            pipeline.stop();
            return false;
        }

        if(pipeline.pause())
        {
            std::cerr << "repeated pause: second pause unexpectedly succeeded\n";
            pipeline.stop();
            return false;
        }

        if(!expect_state(
            pipeline,
            PlayerState::Paused,
            "repeated pause"))
        {
            pipeline.stop();
            return false;
        }

        return pipeline.stop();
    }
    bool test_resume_while_playing_fails()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        if(!start_pipeline(pipeline))
        {
            return false;
        }

        if(pipeline.resume())
        {
            std::cerr << "resume while playing unexpectedly succeeded\n";
            pipeline.stop();
            return false;
        }

        if(!expect_state(
            pipeline,
            PlayerState::Playing,
            "resume while playing"))
        {
            pipeline.stop();
            return false;
        }

        return pipeline.stop();
    }
    bool test_stop_while_paused_ends_stopped()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        if(!start_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.pause())
        {
            std::cerr << "stop while paused: pause failed\n";
            pipeline.stop();
            return false;
        }

        if(!expect_state(
            pipeline,
            PlayerState::Paused,
            "stop while paused before stop"))
        {
            pipeline.stop();
            return false;
        }

        if(!pipeline.stop())
        {
            std::cerr << "stop while paused: stop failed\n";
            return false;
        }

        return expect_state(
            pipeline,
            PlayerState::Stopped,
            "stop while paused");
    }

    bool test_video_output_failure_transitions_to_error()
    {
        MediaPipeline pipeline(
            std::make_unique<miniav::test::TestAudioOutput>(),
            std::make_unique<miniav::test::TestVideoOutput>(
                miniav::test::TestVideoOutputOptions{false, true}));

        if(!start_pipeline(pipeline))
        {
            return false;
        }

        const bool wait_result = pipeline.wait();

        if(wait_result)
        {
            std::cerr
                << "video output failure: wait unexpectedly succeeded\n";
            return false;
        }

        if(pipeline.state() != PlayerState::Error)
        {
            std::cerr
                << "video output failure: expected PlayerState::Error\n";
            return false;
        }

        if(pipeline.exit_reason() != PipelineExitReason::Error)
        {
            std::cerr
                << "video output failure: expected PipelineExitReason::Error\n";
            return false;
        }

        if(pipeline.error_message().empty())
        {
            std::cerr
                << "video output failure: missing error message\n";
            return false;
        }

        return true;
    }

    bool test_audio_output_failure_transitions_to_error()
    {
        MediaPipeline pipeline(
            std::make_unique<miniav::test::TestAudioOutput>(
                miniav::test::TestAudioOutputOptions{false, true}),
            std::make_unique<miniav::test::TestVideoOutput>());
        if(!start_pipeline(pipeline))
        {
            return false;
        }

        const bool wait_result = pipeline.wait();

        if(wait_result)
        {
            std::cerr
                << "audio output failure: wait unexpectedly succeeded\n";
            return false;
        }

        if(pipeline.state() != PlayerState::Error)
        {
            std::cerr
                << "audio output failure: expected PlayerState::Error\n";
            return false;
        }

        if(pipeline.exit_reason() != PipelineExitReason::Error)
        {
            std::cerr
                << "audio output failure: expected PipelineExitReason::Error\n";
            return false;
        }

        if(pipeline.error_message().empty())
        {
            std::cerr
                << "audio output failure: missing error message\n";
            return false;
        }

        return true;
    }

    bool test_video_output_open_failure_transitions_to_error()
    {
        MediaPipeline pipeline(
            std::make_unique<miniav::test::TestAudioOutput>(),
            std::make_unique<miniav::test::TestVideoOutput>(
                miniav::test::TestVideoOutputOptions{true, false}));

        const bool started = pipeline.start(kTestMediaPath);

        if(started && pipeline.wait())
        {
            std::cerr << "video open failure: pipeline unexpectedly completed\n";
            return false;
        }

        return pipeline.state() == PlayerState::Error &&
               pipeline.exit_reason() == PipelineExitReason::Error &&
               !pipeline.error_message().empty();
    }

    bool test_audio_output_open_failure_transitions_to_error()
    {
        MediaPipeline pipeline(
            std::make_unique<miniav::test::TestAudioOutput>(
                miniav::test::TestAudioOutputOptions{true, false}),
            std::make_unique<miniav::test::TestVideoOutput>());

        const bool started = pipeline.start(kTestMediaPath);

        if(started && pipeline.wait())
        {
            std::cerr << "audio open failure: pipeline unexpectedly completed\n";
            return false;
        }

        return pipeline.state() == PlayerState::Error &&
               pipeline.exit_reason() == PipelineExitReason::Error &&
               !pipeline.error_message().empty();
    }
    bool test_error_is_not_overwritten_by_stop()
    {
        MediaPipeline pipeline(
            std::make_unique<miniav::test::TestAudioOutput>(),
            std::make_unique<miniav::test::TestVideoOutput>(
                miniav::test::TestVideoOutputOptions{false, true}));

        if(!start_pipeline(pipeline))
        {
            return false;
        }

        // 等待 VideoRender 真正执行 report_error()。
        //
        // 不能只等待 TestVideoOutput::render() 被调用，
        // 因为 render() 返回 false 后，MediaPipeline 才会调用 report_error()。
        constexpr auto timeout = std::chrono::seconds(2);

        if(!miniav::test::wait_until(
               [&pipeline]()
               {
                   return !pipeline.error_message().empty();
               },
               timeout))
        {
            std::cerr
                << "error vs stop: timeout waiting for injected error\n";

            pipeline.stop();
            return false;
        }

        // 到这里已经可以确定：
        //
        // PipelineExitReason == Error
        //
        // 但 wait() 还没有执行，所以 PlayerState 很可能仍是 Playing。
        if(pipeline.exit_reason() != PipelineExitReason::Error)
        {
            std::cerr
                << "error vs stop: error was not recorded\n";
            return false;
        }

        /*
        * 关键动作：
        *
        * 错误已经发生后，再调用 stop()。
        *
        * stop() 可能完成：
        *     Playing -> Stopping
        *
        * 但最终不能把真实 Error 覆盖成 Stopped。
        */
        const bool stop_result = pipeline.stop();

        // 当前设计下：
        // stop() 发现 Pipeline 最终是 Error，应返回 false。
        if(stop_result)
        {
            std::cerr
                << "error vs stop: stop unexpectedly succeeded\n";
            return false;
        }

        if(pipeline.state() != PlayerState::Error)
        {
            std::cerr
                << "error vs stop: expected PlayerState::Error\n";
            return false;
        }

        if(pipeline.exit_reason() != PipelineExitReason::Error)
        {
            std::cerr
                << "error vs stop: expected PipelineExitReason::Error\n";
            return false;
        }

        if(pipeline.error_message().empty())
        {
            std::cerr
                << "error vs stop: first error message was lost\n";
            return false;
        }

        return true;
    }
    bool test_seek_before_start_fails()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        if(pipeline.seek(5.0))
        {
            std::cerr
                << "seek before start: seek unexpectedly succeeded\n";
            return false;
        }

        return expect_state(
            pipeline,
            PlayerState::Idle,
            "seek before start");
    }
    bool test_invalid_seek_values_fail()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        if(!start_pipeline(pipeline))
        {
            return false;
        }

        const double invalid_targets[] = {
            -1.0,
            std::numeric_limits<double>::quiet_NaN(),
            std::numeric_limits<double>::infinity()
        };

        for(double target : invalid_targets)
        {
            if(!pipeline.seek(target))
            {
                continue;
            }

            std::cerr << "invalid seek value unexpectedly succeeded\n";

            pipeline.stop();
            return false;
        }

        if(!expect_state(
            pipeline,
            PlayerState::Playing,
            "invalid seek value"))
        {
            pipeline.stop();
            return false;
        }

        return pipeline.stop();
    }
    bool test_seek_to_zero_succeeds()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        if(!start_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.seek(0.0))
        {
            std::cerr << "seek to zero: seek failed\n";
            pipeline.stop();
            return false;
        }

        constexpr auto timeout = std::chrono::seconds(2);

        if(!miniav::test::wait_until(
               [&pipeline]()
               {
                   return pipeline.state() != PlayerState::Seeking;
               },
               timeout))
        {
            std::cerr << "seek to zero: timeout waiting for seek\n";
            pipeline.stop();
            return false;
        }

        if(!expect_state(pipeline, PlayerState::Playing, "seek to zero"))
        {
            pipeline.stop();
            return false;
        }

        return pipeline.stop();
    }
    bool test_seek_while_paused_returns_to_paused()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        if(!start_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.pause())
        {
            std::cerr
                << "seek while paused: pause failed\n";

            pipeline.stop();
            return false;
        }

        if(!pipeline.seek(5.0))
        {
            std::cerr
                << "seek while paused: seek failed\n";

            pipeline.stop();
            return false;
        }

        /*
        * seek 是异步由 Demux thread 完成的，
        * 等待它从 Seeking 恢复为 Paused。
        */
        constexpr auto timeout =
            std::chrono::seconds(2);

        if(!miniav::test::wait_until(
               [&pipeline]()
               {
                   return pipeline.state() != PlayerState::Seeking;
               },
               timeout))
        {
            std::cerr
                << "seek while paused: timeout waiting for seek\n";

            pipeline.stop();
            return false;
        }

        if(!expect_state(
            pipeline,
            PlayerState::Paused,
            "seek while paused"))
        {
            pipeline.stop();
            return false;
        }

        /*
        * 验证 seek 完仍然可以正常 resume。
        */
        if(!pipeline.resume())
        {
            std::cerr
                << "seek while paused: resume failed\n";

            pipeline.stop();
            return false;
        }

        if(!expect_state(
            pipeline,
            PlayerState::Playing,
            "seek while paused resume"))
        {
            pipeline.stop();
            return false;
        }

        return pipeline.stop();
    }
    bool test_rapid_repeated_seek_succeeds()
    {
        MediaPipeline pipeline = miniav::test::make_test_pipeline();

        if(!start_pipeline(pipeline))
        {
            return false;
        }

        /*
        * 故意不 sleep。
        *
        * 这是和前面手测最大的区别：
        * 连续提交多个 seek request。
        */
        if(!pipeline.seek(3.0))
        {
            std::cerr
                << "rapid seek: first seek failed\n";

            pipeline.stop();
            return false;
        }

        if(!pipeline.seek(5.0))
        {
            std::cerr
                << "rapid seek: second seek failed\n";

            pipeline.stop();
            return false;
        }

        if(!pipeline.seek(8.0))
        {
            std::cerr
                << "rapid seek: third seek failed\n";

            pipeline.stop();
            return false;
        }

        constexpr auto timeout =
            std::chrono::seconds(2);

        if(!miniav::test::wait_until(
               [&pipeline]()
               {
                   return pipeline.state() != PlayerState::Seeking;
               },
               timeout))
        {
            std::cerr
                << "rapid seek: timeout waiting for seek\n";

            pipeline.stop();
            return false;
        }

        if(!expect_state(
            pipeline,
            PlayerState::Playing,
            "rapid seek"))
        {
            pipeline.stop();
            return false;
        }

        return pipeline.stop();
    }
}

int main()
{
    const miniav::test::TestCase tests[] = {
        {"player state names", test_player_state_names},
        {"initial state is Idle", test_initial_state_is_idle},
        {"empty path becomes Error", test_empty_path_transitions_to_error},
        {"wait before start fails", test_wait_before_start_fails},
        {"start transitions to Playing", test_start_transitions_to_playing},
        {"repeated start fails", test_repeated_start_fails},
        {"stop transitions to Stopped", test_stop_transitions_to_stopped},
        {"repeated stop succeeds", test_repeated_stop_succeeds},
        {"wait transitions to Completed", test_wait_transitions_to_completed},
        {"stop while waiting ends Stopped", test_stop_while_waiting_ends_stopped},
        {"pause and resume transitions", test_pause_resume_transitions},
        {"repeated pause fails", test_repeated_pause_fails},
        {"resume while playing fails", test_resume_while_playing_fails},
        {"stop while paused ends Stopped", test_stop_while_paused_ends_stopped},
        {"video output failure becomes Error", test_video_output_failure_transitions_to_error},
        {"audio output failure becomes Error", test_audio_output_failure_transitions_to_error},
        {"video output open failure becomes Error", test_video_output_open_failure_transitions_to_error},
        {"audio output open failure becomes Error", test_audio_output_open_failure_transitions_to_error},
        {"stop preserves existing Error", test_error_is_not_overwritten_by_stop},
        {"seek before start fails", test_seek_before_start_fails},
        {"invalid seek values fail", test_invalid_seek_values_fail},
        {"seek to zero succeeds", test_seek_to_zero_succeeds},
        {"seek while paused returns Paused", test_seek_while_paused_returns_to_paused},
        {"rapid repeated seek succeeds", test_rapid_repeated_seek_succeeds}
    };

    return miniav::test::run_test_cases("player state", tests);
}
