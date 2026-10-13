#include "Audio/AudioOutput.h"
#include "Pipeline/MediaPipeline.h"
#include "Player/AsyncPlayerController.h"
#include "Player/PlayerController.h"
#include "Video/VideoOutput.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{

using namespace std::chrono_literals;

std::string g_media_a;
std::string g_media_b;
std::string g_corrupt_media;
constexpr auto kControlTimeout = 5s;
constexpr auto kEofTimeout = 15s;

template<typename Predicate>
bool wait_until(Predicate&& predicate, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;

    while(std::chrono::steady_clock::now() < deadline)
    {
        if(predicate())
        {
            return true;
        }

        // AsyncPlayerController deliberately exposes snapshots rather than a
        // public completion condition variable. This short bounded poll only
        // observes public state; race timing is driven by the fake outputs.
        std::this_thread::sleep_for(1ms);
    }

    return predicate();
}

class ScopeExit
{
public:
    explicit ScopeExit(std::function<void()> function)
        : function_(std::move(function))
    {
    }

    ~ScopeExit()
    {
        if(function_)
        {
            function_();
        }
    }

    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;

private:
    std::function<void()> function_;
};

class StartGate
{
public:
    explicit StartGate(std::size_t participants)
        : participants_(participants)
    {
    }

    void arrive_and_wait()
    {
        std::unique_lock<std::mutex> lock(mutex_);

        ++arrived_;
        cv_.notify_all();

        cv_.wait(lock, [this]()
        {
            return released_;
        });
    }

    bool release_when_ready(std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(mutex_);

        if(!cv_.wait_for(lock, timeout, [this]()
           {
               return arrived_ == participants_;
           }))
        {
            released_ = true;
            lock.unlock();
            cv_.notify_all();
            return false;
        }

        released_ = true;
        lock.unlock();
        cv_.notify_all();
        return true;
    }

private:
    const std::size_t participants_;
    std::size_t arrived_ = 0;
    bool released_ = false;
    std::mutex mutex_;
    std::condition_variable cv_;
};

struct AudioPlan
{
    bool fail_first_write = false;
    bool hold_writes = false;
    bool block_request_stop = false;

    // Zero means close() never blocks. A positive value keeps close() inside
    // the output until the cancellation path has called request_stop() this
    // many times.
    std::size_t close_release_stop_count = 0;
};

class AudioProbe
{
public:
    explicit AudioProbe(AudioPlan plan = {})
        : plan_(plan),
          writes_released_(!plan.hold_writes),
          stop_return_released_(!plan.block_request_stop)
    {
    }

    bool wait_for_close(
        AudioCloseMode mode,
        std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(mutex_);

        return cv_.wait_for(lock, timeout, [this, mode]()
        {
            return close_entered_ && close_mode_.has_value() &&
                   *close_mode_ == mode;
        });
    }

    bool wait_for_stop_requests(
        std::size_t count,
        std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(mutex_);

        return cv_.wait_for(lock, timeout, [this, count]()
        {
            return stop_requests_ >= count;
        });
    }

    bool wait_for_open(std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(mutex_);

        return cv_.wait_for(lock, timeout, [this]()
        {
            return output_opened_;
        });
    }

    void release_writes()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            writes_released_ = true;
        }

        cv_.notify_all();
    }

    void release_stop_return()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_return_released_ = true;
        }

        cv_.notify_all();
    }

    std::size_t stop_requests() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return stop_requests_;
    }

    double applied_volume() const
    {
        return volume_.load(std::memory_order_relaxed);
    }

private:
    friend class ControlledAudioOutput;

    const AudioPlan plan_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;

    bool output_opened_ = false;
    bool close_entered_ = false;
    bool writes_released_ = true;
    bool stop_return_released_ = true;
    std::optional<AudioCloseMode> close_mode_;
    std::size_t write_calls_ = 0;
    std::size_t stop_requests_ = 0;

    std::atomic<int> sample_rate_{0};
    std::atomic<int> channels_{0};
    std::atomic<std::uint64_t> total_samples_{0};
    std::atomic<double> volume_{1.0};
    std::atomic<bool> muted_{false};
};

class ControlledAudioOutput final : public AudioOutput
{
public:
    explicit ControlledAudioOutput(std::shared_ptr<AudioProbe> probe)
        : probe_(std::move(probe))
    {
    }

    bool open(int sample_rate, int channels) override
    {
        if(sample_rate <= 0 || channels <= 0)
        {
            return false;
        }

        {
            std::lock_guard<std::mutex> lock(probe_->mutex_);
            probe_->sample_rate_.store(sample_rate, std::memory_order_relaxed);
            probe_->channels_.store(channels, std::memory_order_relaxed);
            probe_->output_opened_ = true;
        }

        probe_->cv_.notify_all();
        return true;
    }

    bool write(const AudioBuffer& buffer) override
    {
        const int sample_rate =
            probe_->sample_rate_.load(std::memory_order_relaxed);
        const int channels =
            probe_->channels_.load(std::memory_order_relaxed);

        if(sample_rate <= 0 || channels <= 0 ||
           buffer.sample_rate != sample_rate ||
           buffer.channels != channels || buffer.samples < 0)
        {
            return false;
        }

        std::unique_lock<std::mutex> lock(probe_->mutex_);

        ++probe_->write_calls_;
        const std::size_t write_number = probe_->write_calls_;
        probe_->cv_.notify_all();

        if(probe_->plan_.fail_first_write && write_number == 1)
        {
            return false;
        }

        if(probe_->plan_.hold_writes)
        {
            probe_->cv_.wait(lock, [this]()
            {
                return probe_->writes_released_ ||
                       probe_->stop_requests_ > 0;
            });

            if(probe_->stop_requests_ > 0)
            {
                return false;
            }
        }

        lock.unlock();

        probe_->total_samples_.fetch_add(
            static_cast<std::uint64_t>(buffer.samples),
            std::memory_order_relaxed);

        return true;
    }

    double clock_seconds() const override
    {
        const int sample_rate =
            probe_->sample_rate_.load(std::memory_order_relaxed);

        if(sample_rate <= 0)
        {
            return 0.0;
        }

        return static_cast<double>(
                   probe_->total_samples_.load(std::memory_order_relaxed)) /
               static_cast<double>(sample_rate);
    }

    bool clock_started() const override
    {
        return probe_->total_samples_.load(std::memory_order_relaxed) > 0;
    }

    void request_stop() override
    {
        std::unique_lock<std::mutex> lock(probe_->mutex_);

        ++probe_->stop_requests_;
        probe_->cv_.notify_all();

        if(probe_->plan_.block_request_stop)
        {
            probe_->cv_.wait(lock, [this]()
            {
                return probe_->stop_return_released_;
            });
        }
    }

    void close(AudioCloseMode mode) override
    {
        std::unique_lock<std::mutex> lock(probe_->mutex_);

        probe_->close_entered_ = true;
        probe_->close_mode_ = mode;
        probe_->cv_.notify_all();

        if(probe_->plan_.close_release_stop_count > 0)
        {
            probe_->cv_.wait(lock, [this]()
            {
                return probe_->stop_requests_ >=
                       probe_->plan_.close_release_stop_count;
            });
        }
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
        if(!std::isfinite(volume) || volume < 0.0 || volume > 1.0)
        {
            return false;
        }

        probe_->volume_.store(volume, std::memory_order_relaxed);
        return true;
    }

    void set_muted(bool muted) override
    {
        probe_->muted_.store(muted, std::memory_order_relaxed);
    }

    double volume() const override
    {
        return probe_->volume_.load(std::memory_order_relaxed);
    }

    bool muted() const override
    {
        return probe_->muted_.load(std::memory_order_relaxed);
    }

private:
    std::shared_ptr<AudioProbe> probe_;
};

struct VideoPlan
{
    bool block_generation_change = false;
};

class VideoProbe
{
public:
    explicit VideoProbe(VideoPlan plan = {})
        : plan_(plan),
          generation_released_(!plan.block_generation_change)
    {
    }

    bool wait_for_generation_change(std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(mutex_);

        return cv_.wait_for(lock, timeout, [this]()
        {
            return generation_change_entered_;
        });
    }

    void release_generation_change()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            generation_released_ = true;
        }

        cv_.notify_all();
    }

private:
    friend class ControlledVideoOutput;

    const VideoPlan plan_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool generation_change_entered_ = false;
    bool generation_released_ = true;
    std::atomic<std::size_t> rendered_frames_{0};
};

class ControlledVideoOutput final : public VideoOutput
{
public:
    explicit ControlledVideoOutput(std::shared_ptr<VideoProbe> probe)
        : probe_(std::move(probe))
    {
    }

    bool open(int width, int height) override
    {
        return width > 0 && height > 0;
    }

    bool render(const AVFrame&) override
    {
        probe_->rendered_frames_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    void close() override
    {
    }

    void set_generation(std::uint64_t generation) override
    {
        if(generation == 0 || !probe_->plan_.block_generation_change)
        {
            return;
        }

        std::unique_lock<std::mutex> lock(probe_->mutex_);

        probe_->generation_change_entered_ = true;
        probe_->cv_.notify_all();

        probe_->cv_.wait(lock, [this]()
        {
            return probe_->generation_released_;
        });
    }

private:
    std::shared_ptr<VideoProbe> probe_;
};

std::unique_ptr<MediaPipeline> make_pipeline(
    const std::shared_ptr<AudioProbe>& audio_probe,
    const std::shared_ptr<VideoProbe>& video_probe)
{
    return std::make_unique<MediaPipeline>(
        std::make_unique<ControlledAudioOutput>(audio_probe),
        std::make_unique<ControlledVideoOutput>(video_probe));
}

PlayerController::PipelineFactory make_factory(
    std::shared_ptr<AudioProbe> audio_probe,
    std::shared_ptr<VideoProbe> video_probe)
{
    return [audio_probe = std::move(audio_probe),
            video_probe = std::move(video_probe)]()
    {
        return make_pipeline(audio_probe, video_probe);
    };
}

bool wait_for_command(
    AsyncPlayerController& controller,
    std::uint64_t command_id,
    CommandPhase phase,
    std::chrono::milliseconds timeout = kControlTimeout)
{
    return wait_until([&controller, command_id, phase]()
    {
        const AsyncPlayerStatus status = controller.status();

        return status.command.id == command_id &&
               status.command.phase == phase;
    }, timeout);
}

bool submit_and_wait(
    AsyncPlayerController& controller,
    PlayerCommand command,
    const char* operation)
{
    if(!controller.submit(std::move(command)))
    {
        std::cerr << operation << ": command rejected\n";
        return false;
    }

    const std::uint64_t command_id = controller.status().command.id;

    if(!wait_for_command(controller, command_id, CommandPhase::Succeeded))
    {
        const AsyncPlayerStatus status = controller.status();

        std::cerr
            << operation
            << ": command did not succeed, phase="
            << static_cast<int>(status.command.phase)
            << ", error=" << status.command.error_message << '\n';

        return false;
    }

    return true;
}

bool close_and_wait(AsyncPlayerController& controller, const char* test_name)
{
    controller.request_close();

    if(!wait_until([&controller]()
       {
           return controller.closed();
       }, kControlTimeout))
    {
        std::cerr << test_name << ": Close timed out\n";
        return false;
    }

    return true;
}

bool test_close_at_eof()
{
    constexpr const char* kName = "Close x EOF";

    const auto audio = std::make_shared<AudioProbe>(AudioPlan{
        false,
        false,
        false,
        1
    });
    const auto video = std::make_shared<VideoProbe>();

    AsyncPlayerController controller(make_factory(audio, video));

    if(!submit_and_wait(
           controller,
           {PlayerCommandType::Open, g_media_a},
           kName))
    {
        return false;
    }

    if(!submit_and_wait(
           controller,
           {PlayerCommandType::Seek, "", 38.0},
           kName))
    {
        return false;
    }

    // Drain close is entered only after demux EOF and all buffered PCM have
    // been consumed. The fake keeps that worker inside close() until Close
    // drives the pipeline cancellation path.
    if(!audio->wait_for_close(AudioCloseMode::Drain, kEofTimeout))
    {
        std::cerr << kName << ": EOF drain was not observed\n";
        return false;
    }

    if(!close_and_wait(controller, kName))
    {
        return false;
    }

    const PlayerSnapshot final_snapshot = controller.snapshot();

    if(final_snapshot.state != PlayerState::Stopped ||
       !final_snapshot.error_message.empty() ||
       audio->stop_requests() < 1)
    {
        std::cerr << kName << ": invalid final state\n";
        return false;
    }

    return true;
}

bool test_close_during_output_error()
{
    constexpr const char* kName = "Close x Output Error";

    const auto audio = std::make_shared<AudioProbe>(AudioPlan{
        true,
        false,
        false,
        2
    });
    const auto video = std::make_shared<VideoProbe>();

    AsyncPlayerController controller(make_factory(audio, video));

    if(!controller.submit({PlayerCommandType::Open, g_media_a}))
    {
        std::cerr << kName << ": Open rejected\n";
        return false;
    }

    // The first failed write reports the real pipeline error and contributes
    // stop request #1. Discard close waits for #2, which can only come from
    // the concurrently requested controller Close path.
    if(!audio->wait_for_close(AudioCloseMode::Discard, kControlTimeout))
    {
        std::cerr << kName << ": injected output error was not observed\n";
        return false;
    }

    if(!close_and_wait(controller, kName))
    {
        return false;
    }

    const PlayerSnapshot final_snapshot = controller.snapshot();

    if(final_snapshot.state != PlayerState::Error ||
       final_snapshot.error_message.find("AudioOutput write failed") ==
           std::string::npos ||
       audio->stop_requests() < 2)
    {
        std::cerr
            << kName
            << ": error was lost while Close was running: "
            << final_snapshot.error_message << '\n';
        return false;
    }

    return true;
}

bool test_close_during_decoder_error()
{
    constexpr const char* kName = "Close x Decoder Error";

    const auto audio = std::make_shared<AudioProbe>(AudioPlan{
        false,
        false,
        false,
        2
    });
    const auto video = std::make_shared<VideoProbe>();

    AsyncPlayerController controller(make_factory(audio, video));

    if(!controller.submit({PlayerCommandType::Open, g_corrupt_media}))
    {
        std::cerr << kName << ": Open rejected\n";
        return false;
    }

    // The corrupt fixture reaches a real video decoder failure. Its first
    // cancellation enters the audio discard close and waits here; Close then
    // issues the second cancellation, forcing the two paths to overlap.
    if(!audio->wait_for_close(AudioCloseMode::Discard, kEofTimeout))
    {
        std::cerr << kName << ": decoder error cleanup was not observed\n";
        return false;
    }

    if(!close_and_wait(controller, kName))
    {
        return false;
    }

    const PlayerSnapshot final_snapshot = controller.snapshot();

    if(final_snapshot.state != PlayerState::Error ||
       final_snapshot.error_message.find("Decoder") == std::string::npos ||
       audio->stop_requests() < 2)
    {
        std::cerr
            << kName
            << ": decoder error was lost while Close was running: "
            << final_snapshot.error_message << '\n';
        return false;
    }

    return true;
}

bool test_seek_stop_overlap()
{
    constexpr const char* kName = "Seek x Stop";

    const auto audio = std::make_shared<AudioProbe>(AudioPlan{
        false,
        true,
        false,
        0
    });
    const auto video = std::make_shared<VideoProbe>(VideoPlan{true});

    AsyncPlayerController controller(make_factory(audio, video));
    ScopeExit release_generation([video]()
    {
        video->release_generation_change();
    });

    if(!submit_and_wait(
           controller,
           {PlayerCommandType::Open, g_media_a},
           kName))
    {
        return false;
    }

    if(!controller.submit({PlayerCommandType::Seek, "", 3.0}))
    {
        std::cerr << kName << ": Seek rejected\n";
        return false;
    }

    if(!video->wait_for_generation_change(kControlTimeout))
    {
        std::cerr << kName << ": seek did not reach generation switch\n";
        return false;
    }

    if(!controller.submit({PlayerCommandType::Stop, "", 0.0}))
    {
        std::cerr << kName << ": Stop rejected\n";
        return false;
    }

    const std::uint64_t stop_id = controller.status().command.id;

    if(!audio->wait_for_stop_requests(1, kControlTimeout))
    {
        std::cerr << kName << ": Stop did not enter cancellation\n";
        return false;
    }

    video->release_generation_change();

    if(!wait_for_command(controller, stop_id, CommandPhase::Succeeded) ||
       controller.snapshot().state != PlayerState::Stopped)
    {
        std::cerr << kName << ": Stop did not win the overlap\n";
        return false;
    }

    return close_and_wait(controller, kName);
}

bool test_rapid_a_stop_b()
{
    constexpr const char* kName = "rapid A -> Stop -> B";

    const auto first_audio = std::make_shared<AudioProbe>(AudioPlan{
        false,
        true,
        true,
        0
    });
    const auto first_video = std::make_shared<VideoProbe>();
    const auto second_audio = std::make_shared<AudioProbe>(AudioPlan{
        false,
        true,
        false,
        0
    });
    const auto second_video = std::make_shared<VideoProbe>();

    std::atomic<int> session_count{0};

    PlayerController::PipelineFactory factory =
        [first_audio, first_video, second_audio, second_video,
         &session_count]()
        {
            const int session = session_count.fetch_add(1);

            if(session == 0)
            {
                return make_pipeline(first_audio, first_video);
            }

            return make_pipeline(second_audio, second_video);
        };

    AsyncPlayerController controller(std::move(factory));
    ScopeExit release_first_stop([first_audio]()
    {
        first_audio->release_stop_return();
    });

    if(!submit_and_wait(
           controller,
           {PlayerCommandType::Open, g_media_a},
           kName))
    {
        return false;
    }

    if(!controller.submit({PlayerCommandType::Stop, "", 0.0}))
    {
        std::cerr << kName << ": Stop rejected\n";
        return false;
    }

    if(!first_audio->wait_for_stop_requests(1, kControlTimeout))
    {
        std::cerr << kName << ": Stop did not enter first session\n";
        return false;
    }

    // Stop is now executing and cannot finish until the gate is released.
    // Queue B during that interval to verify it survives and creates a fresh
    // pipeline only after A has been fully reclaimed.
    if(!controller.submit({PlayerCommandType::Open, g_media_b}))
    {
        first_audio->release_stop_return();
        std::cerr << kName << ": Open B rejected\n";
        return false;
    }

    const std::uint64_t open_b_id = controller.status().command.id;
    first_audio->release_stop_return();

    if(!wait_for_command(controller, open_b_id, CommandPhase::Succeeded) ||
       controller.snapshot().state != PlayerState::Playing ||
       session_count.load() != 2)
    {
        std::cerr << kName << ": B did not replace A cleanly\n";
        return false;
    }

    if(!second_audio->wait_for_open(kControlTimeout))
    {
        std::cerr << kName << ": B audio output was not opened\n";
        return false;
    }

    return close_and_wait(controller, kName);
}

bool test_concurrent_volume_updates()
{
    constexpr const char* kName = "concurrent volume updates";
    constexpr int kWriterCount = 4;
    constexpr int kUpdatesPerWriter = 250;

    const auto audio = std::make_shared<AudioProbe>(AudioPlan{
        false,
        true,
        false,
        0
    });
    const auto video = std::make_shared<VideoProbe>();

    AsyncPlayerController controller(make_factory(audio, video));

    if(!submit_and_wait(
           controller,
           {PlayerCommandType::Open, g_media_a},
           kName))
    {
        return false;
    }

    StartGate start_gate(kWriterCount);
    std::atomic<bool> submissions_valid{true};
    std::vector<std::thread> writers;

    for(int writer = 0; writer < kWriterCount; ++writer)
    {
        writers.emplace_back([&controller, &start_gate,
                              &submissions_valid, writer]()
        {
            start_gate.arrive_and_wait();

            for(int update = 0; update < kUpdatesPerWriter; ++update)
            {
                const int step = (writer * 17 + update) % 101;
                PlayerCommand command;
                command.type = PlayerCommandType::SetVolume;
                command.volume = static_cast<double>(step) / 100.0;

                if(!controller.submit(std::move(command)))
                {
                    submissions_valid.store(false);
                    return;
                }
            }
        });
    }

    const bool all_ready = start_gate.release_when_ready(kControlTimeout);

    for(std::thread& writer : writers)
    {
        writer.join();
    }

    if(!all_ready || !submissions_valid.load())
    {
        std::cerr << kName << ": concurrent submission failed\n";
        return false;
    }

    PlayerCommand sentinel;
    sentinel.type = PlayerCommandType::SetVolume;
    sentinel.volume = 0.375;

    if(!submit_and_wait(controller, std::move(sentinel), kName))
    {
        return false;
    }

    const PlayerSnapshot snapshot = controller.snapshot();

    if(snapshot.state != PlayerState::Playing ||
       std::abs(snapshot.volume - 0.375) > 1e-12 ||
       std::abs(audio->applied_volume() - 0.375) > 1e-12)
    {
        std::cerr << kName << ": final volume was not applied atomically\n";
        return false;
    }

    return close_and_wait(controller, kName);
}

bool test_concurrent_snapshot_reads()
{
    constexpr const char* kName = "concurrent Snapshot reads";
    constexpr int kReaderCount = 4;
    constexpr int kReadsPerThread = 4000;
    constexpr int kControlUpdates = 1000;

    const auto audio = std::make_shared<AudioProbe>(AudioPlan{
        false,
        true,
        false,
        0
    });
    const auto video = std::make_shared<VideoProbe>();

    PlayerController controller(make_factory(audio, video));

    if(!controller.open(g_media_a))
    {
        std::cerr << kName << ": Open failed\n";
        return false;
    }

    StartGate start_gate(kReaderCount + 1);
    std::atomic<bool> snapshots_valid{true};
    std::vector<std::thread> readers;

    for(int index = 0; index < kReaderCount; ++index)
    {
        readers.emplace_back([&controller, &start_gate, &snapshots_valid]()
        {
            start_gate.arrive_and_wait();

            for(int read = 0; read < kReadsPerThread; ++read)
            {
                const PlayerSnapshot snapshot = controller.snapshot();

                if(!std::isfinite(snapshot.position_seconds) ||
                   snapshot.position_seconds < 0.0 ||
                   !std::isfinite(snapshot.duration_seconds) ||
                   snapshot.duration_seconds < 0.0 ||
                   !std::isfinite(snapshot.volume) ||
                   snapshot.volume < 0.0 || snapshot.volume > 1.0 ||
                   !snapshot.media_info_valid ||
                   !snapshot.error_message.empty())
                {
                    snapshots_valid.store(false);
                    return;
                }
            }
        });
    }

    std::thread controls([&controller, &start_gate, &snapshots_valid]()
    {
        start_gate.arrive_and_wait();

        for(int update = 0; update < kControlUpdates; ++update)
        {
            const double volume =
                static_cast<double>(update % 101) / 100.0;

            if(!controller.set_volume(volume))
            {
                snapshots_valid.store(false);
                return;
            }

            controller.set_muted((update % 2) != 0);
        }
    });

    const bool all_ready =
        start_gate.release_when_ready(kControlTimeout);

    controls.join();

    for(std::thread& reader : readers)
    {
        reader.join();
    }

    controller.set_muted(false);

    const bool stopped = controller.stop();

    if(!all_ready || !snapshots_valid.load() || !stopped ||
       controller.snapshot().state != PlayerState::Stopped)
    {
        std::cerr << kName << ": invalid data or shutdown failure\n";
        return false;
    }

    return true;
}

bool test_repeated_session_control()
{
    constexpr const char* kName = "repeated session control";
    constexpr int kIterations = 12;

    std::atomic<int> session_count{0};
    std::mutex probes_mutex;
    std::vector<std::shared_ptr<AudioProbe>> audio_probes;

    PlayerController controller(
        [&session_count, &probes_mutex, &audio_probes]()
        {
            auto audio = std::make_shared<AudioProbe>(AudioPlan{
                false,
                true,
                false,
                0
            });
            auto video = std::make_shared<VideoProbe>();

            {
                std::lock_guard<std::mutex> lock(probes_mutex);
                audio_probes.push_back(audio);
            }

            session_count.fetch_add(1);
            return make_pipeline(audio, video);
        });

    for(int iteration = 0; iteration < kIterations; ++iteration)
    {
        const double volume =
            static_cast<double>((iteration * 13) % 101) / 100.0;

        if(!controller.set_volume(volume) ||
           !controller.open(
               (iteration % 2) == 0 ? g_media_a : g_media_b))
        {
            std::cerr << kName << ": Open failed at " << iteration << '\n';
            return false;
        }

        const PlayerSnapshot opened = controller.snapshot();

        if(opened.state != PlayerState::Playing ||
           !opened.media_info_valid ||
           std::abs(opened.volume - volume) > 1e-12)
        {
            std::cerr << kName << ": invalid Open snapshot at "
                      << iteration << '\n';
            return false;
        }

        if(iteration % 3 == 0)
        {
            if(!controller.pause() || !controller.resume())
            {
                std::cerr << kName << ": pause/resume failed at "
                          << iteration << '\n';
                return false;
            }
        }

        if(iteration % 2 == 0 && !controller.seek(1.0))
        {
            std::cerr << kName << ": Seek failed at " << iteration << '\n';
            return false;
        }

        if(!controller.stop() ||
           controller.snapshot().state != PlayerState::Stopped)
        {
            std::cerr << kName << ": Stop failed at " << iteration << '\n';
            return false;
        }
    }

    if(session_count.load() != kIterations)
    {
        std::cerr << kName << ": wrong pipeline count\n";
        return false;
    }

    std::lock_guard<std::mutex> lock(probes_mutex);

    for(const auto& probe : audio_probes)
    {
        if(probe->stop_requests() == 0)
        {
            std::cerr << kName << ": a session was not cancelled\n";
            return false;
        }
    }

    return true;
}

struct TestCase
{
    const char* name;
    bool (*run)();
};

} // namespace

int main(int argc, char* argv[])
{
    if(argc != 4)
    {
        std::cerr
            << "usage: r5_concurrency_test <media-a> <media-b> "
               "<corrupt-media>\n";
        return 2;
    }

    g_media_a = argv[1];
    g_media_b = argv[2];
    g_corrupt_media = argv[3];

    const TestCase tests[] = {
        {"Close x EOF", test_close_at_eof},
        {"Close x Output Error", test_close_during_output_error},
        {"Close x Decoder Error", test_close_during_decoder_error},
        {"Seek x Stop", test_seek_stop_overlap},
        {"rapid A -> Stop -> B", test_rapid_a_stop_b},
        {"concurrent volume updates", test_concurrent_volume_updates},
        {"concurrent Snapshot reads", test_concurrent_snapshot_reads},
        {"repeated session control", test_repeated_session_control}
    };

    for(const TestCase& test : tests)
    {
        std::cout << "[ RUN      ] " << test.name << '\n';

        if(!test.run())
        {
            std::cerr << "[  FAILED  ] " << test.name << '\n';
            return 1;
        }

        std::cout << "[       OK ] " << test.name << '\n';
    }

    std::cout << "R5 concurrency checks passed\n";
    return 0;
}
