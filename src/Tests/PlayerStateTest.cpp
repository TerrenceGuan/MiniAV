#include "Pipeline/MediaPipeline.h"

#include <iostream>
#include <atomic>
#include <chrono>
#include <thread>

constexpr const char* kTestMediaPath = "samples/BeatTest.mp4";

bool prepare_pipeline(MediaPipeline& pipeline)
{
    if(!pipeline.open(kTestMediaPath))
    {
        std::cerr << "prepare pipeline: open failed\n";
        return false;
    }

    if(pipeline.state() != PlayerState::Opened)
    {
        std::cerr << "prepare pipeline: expected Opened after open\n";
        return false;
    }

    if(!pipeline.prepare_decoder())
    {
        std::cerr << "prepare pipeline: prepare_decoder failed\n";
        return false;
    }

    if(pipeline.state() != PlayerState::Ready)
    {
        std::cerr << "prepare pipeline: expected Ready after prepare_decoder\n";
        return false;
    }

    return true;
}

namespace
{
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
        MediaPipeline pipeline;

        return expect_state(pipeline, PlayerState::Idle, "initial state");
    }

    bool test_start_before_open_fails()
    {
        MediaPipeline pipeline;

        if(pipeline.start())
        {
            std::cerr << "start before open: start unexpectedly succeeded\n";

            return false;
        }

        return expect_state(pipeline, PlayerState::Idle, "start before open");
    }

    bool test_prepare_before_open_fails()
    {
        MediaPipeline pipeline;

        if(pipeline.prepare_decoder())
        {
            std::cerr << "prepare before open: prepare unexpectedly succeeded\n";

            return false;
        }

        return expect_state(pipeline, PlayerState::Idle, "prepare before open");
    }

    bool test_wait_before_start_fails()
    {
        MediaPipeline pipeline;

        if(pipeline.wait())
        {
            std::cerr << "wait before start: wait unexpectedly succeeded\n";

            return false;
        }

        return expect_state(pipeline, PlayerState::Idle, "wait before start");
    }
    bool test_open_transitions_to_opened()
    {
        MediaPipeline pipeline;

        if(!pipeline.open(kTestMediaPath))
        {
            std::cerr << "open transition: open failed\n";
            return false;
        }

        return expect_state(
            pipeline,
            PlayerState::Opened,
            "open transition");
    }

    bool test_repeated_open_fails()
    {
        MediaPipeline pipeline;

        if(!pipeline.open(kTestMediaPath))
        {
            std::cerr << "repeated open: initial open failed\n";
            return false;
        }

        if(pipeline.open(kTestMediaPath))
        {
            std::cerr << "repeated open: second open unexpectedly succeeded\n";
            return false;
        }

        return expect_state(
            pipeline,
            PlayerState::Opened,
            "repeated open");
    }

    bool test_prepare_transitions_to_ready()
    {
        MediaPipeline pipeline;

        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        return expect_state(
            pipeline,
            PlayerState::Ready,
            "prepare transition");
    }
    bool test_start_transitions_to_playing()
    {
        MediaPipeline pipeline;

        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.start())
        {
            std::cerr << "start transition: start failed\n";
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
        MediaPipeline pipeline;

        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.start())
        {
            std::cerr << "repeated start: first start failed\n";
            return false;
        }

        if(pipeline.start())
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
        MediaPipeline pipeline;

        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.start())
        {
            std::cerr << "stop transition: start failed\n";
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
        MediaPipeline pipeline;

        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.start())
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
        MediaPipeline pipeline;

        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.start())
        {
            std::cerr << "wait transition: start failed\n";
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
        MediaPipeline pipeline;

        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.start())
        {
            std::cerr << "stop while waiting: start failed\n";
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
        MediaPipeline pipeline;

        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.start())
        {
            std::cerr << "pause resume: start failed\n";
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
        MediaPipeline pipeline;

        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.start())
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
        MediaPipeline pipeline;

        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.start())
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
        MediaPipeline pipeline;

        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.start())
        {
            std::cerr << "stop while paused: start failed\n";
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

    class TestAudioOutput : public AudioOutput
    {
    public:
        bool open(int sample_rate, int channels) override
        {
            opened_ = sample_rate > 0 && channels > 0;
            return opened_;
        }

        bool write(const AudioBuffer&) override
        {
            return opened_ && !stop_requested_;
        }

        double clock_seconds() const override
        {
            return 0.0;
        }

        bool clock_started() const override
        {
            return opened_;
        }

        void request_stop() override
        {
            stop_requested_ = true;
        }

        void close(AudioCloseMode) override
        {
            opened_ = false;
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
        bool opened_ = false;
        bool stop_requested_ = false;
        double volume_ = 1.0;
        bool muted_ = false;
    };
    class FailingVideoOutput : public VideoOutput
    {
    public:
        bool open(int, int) override
        {
            return true;
        }

        bool render(const AVFrame&) override
        {
            return false;
        }

        void close() override
        {
        }
    };
    bool test_video_output_failure_transitions_to_error()
    {
        MediaPipeline pipeline(
            std::make_unique<TestAudioOutput>(),
            std::make_unique<FailingVideoOutput>());

        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.start())
        {
            std::cerr << "video output failure: start failed\n";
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

    class FailingAudioOutput : public AudioOutput
    {
    public:
        bool open(int sample_rate, int channels) override
        {
            opened_ = sample_rate > 0 && channels > 0;
            return opened_;
        }

        bool write(const AudioBuffer&) override
        {
            // 模拟真实 AudioOutput 写入失败。
            return false;
        }

        double clock_seconds() const override
        {
            return 0.0;
        }

        bool clock_started() const override
        {
            return opened_;
        }

        void request_stop() override
        {
            stop_requested_ = true;
        }

        void close(AudioCloseMode) override
        {
            opened_ = false;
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
        bool opened_ = false;
        bool stop_requested_ = false;
        double volume_ = 1.0;
        bool muted_ = false;
    };

    class TestVideoOutput : public VideoOutput
    {
    public:
        bool open(int width, int height) override
        {
            opened_ = width > 0 && height > 0;
            return opened_;
        }

        bool render(const AVFrame&) override
        {
            return opened_;
        }

        void close() override
        {
            opened_ = false;
        }

    private:
        bool opened_ = false;
    };

    bool test_audio_output_failure_transitions_to_error()
    {
        MediaPipeline pipeline(
    std::make_unique<FailingAudioOutput>(),
    std::make_unique<TestVideoOutput>());
        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.start())
        {
            std::cerr << "audio output failure: start failed\n";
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
    bool test_error_is_not_overwritten_by_stop()
    {
        MediaPipeline pipeline(
            std::make_unique<TestAudioOutput>(),
            std::make_unique<FailingVideoOutput>());

        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.start())
        {
            std::cerr << "error vs stop: start failed\n";
            return false;
        }

        // 等待 VideoRender 真正执行 report_error()。
        //
        // 不能只等待 FailingVideoOutput::render() 被调用，
        // 因为 render() 返回 false 后，MediaPipeline 才会调用 report_error()。
        constexpr auto timeout = std::chrono::seconds(2);

        const auto deadline =
            std::chrono::steady_clock::now() + timeout;

        while(pipeline.error_message().empty())
        {
            if(std::chrono::steady_clock::now() >= deadline)
            {
                std::cerr
                    << "error vs stop: timeout waiting for injected error\n";

                pipeline.stop();
                return false;
            }

            std::this_thread::sleep_for(
                std::chrono::milliseconds(1));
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
        MediaPipeline pipeline;

        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        if(pipeline.seek(5.0))
        {
            std::cerr
                << "seek before start: seek unexpectedly succeeded\n";
            return false;
        }

        return expect_state(
            pipeline,
            PlayerState::Ready,
            "seek before start");
    }
    bool test_negative_seek_fails()
    {
        MediaPipeline pipeline;

        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.start())
        {
            std::cerr
                << "negative seek: start failed\n";
            return false;
        }

        if(pipeline.seek(-1.0))
        {
            std::cerr
                << "negative seek: seek unexpectedly succeeded\n";

            pipeline.stop();
            return false;
        }

        if(!expect_state(
            pipeline,
            PlayerState::Playing,
            "negative seek"))
        {
            pipeline.stop();
            return false;
        }

        return pipeline.stop();
    }
    bool test_seek_while_paused_returns_to_paused()
    {
        MediaPipeline pipeline;

        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.start())
        {
            std::cerr
                << "seek while paused: start failed\n";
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

        const auto deadline =
            std::chrono::steady_clock::now() + timeout;

        while(pipeline.state() == PlayerState::Seeking)
        {
            if(std::chrono::steady_clock::now() >= deadline)
            {
                std::cerr
                    << "seek while paused: timeout waiting for seek\n";

                pipeline.stop();
                return false;
            }

            std::this_thread::sleep_for(
                std::chrono::milliseconds(1));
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
        MediaPipeline pipeline;

        if(!prepare_pipeline(pipeline))
        {
            return false;
        }

        if(!pipeline.start())
        {
            std::cerr
                << "rapid seek: start failed\n";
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

        const auto deadline =
            std::chrono::steady_clock::now() + timeout;

        while(pipeline.state() == PlayerState::Seeking)
        {
            if(std::chrono::steady_clock::now() >= deadline)
            {
                std::cerr
                    << "rapid seek: timeout waiting for seek\n";

                pipeline.stop();
                return false;
            }

            std::this_thread::sleep_for(
                std::chrono::milliseconds(1));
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
    if(!test_initial_state_is_idle() ||
        !test_start_before_open_fails() ||
        !test_prepare_before_open_fails() ||
        !test_wait_before_start_fails() ||
        !test_open_transitions_to_opened() ||
        !test_repeated_open_fails() ||
        !test_prepare_transitions_to_ready() ||
        !test_start_transitions_to_playing() ||
        !test_repeated_start_fails() ||
        !test_stop_transitions_to_stopped() ||
        !test_repeated_stop_succeeds() ||
        !test_wait_transitions_to_completed() ||
        !test_stop_while_waiting_ends_stopped() ||
        !test_pause_resume_transitions() ||
        !test_repeated_pause_fails() ||
        !test_resume_while_playing_fails() ||
        !test_stop_while_paused_ends_stopped() ||
        !test_video_output_failure_transitions_to_error() ||
        !test_audio_output_failure_transitions_to_error() ||
        !test_error_is_not_overwritten_by_stop() ||
        !test_seek_before_start_fails() ||
        !test_negative_seek_fails() ||
        !test_seek_while_paused_returns_to_paused() ||
        !test_rapid_repeated_seek_succeeds() )
        {
            return 1;
        }

    std::cout << "player state checks passed\n";

    return 0;
}
