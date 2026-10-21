#pragma once

#include "Audio/AudioOutput.h"
#include "Video/VideoOutput.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace miniav::test
{

struct TestAudioOutputOptions
{
    bool fail_open = false;
    bool fail_write = false;
    double playback_rate = 20.0;
    std::chrono::milliseconds max_queued_duration{250};
    bool fail_set_volume = false;
};

class TestAudioOutput final : public AudioOutput
{
public:
    explicit TestAudioOutput(TestAudioOutputOptions options = {})
        : options_(options)
    {
    }

    void request_stop() override
    {
        stop_requested_.store(true, std::memory_order_release);
        playback_cv_.notify_all();
    }

    bool open(int sample_rate, int channels) override
    {
        if(options_.fail_open || sample_rate <= 0 || channels <= 0)
        {
            return false;
        }

        std::lock_guard<std::mutex> lock(playback_mutex_);

        sample_rate_ = sample_rate;
        channels_ = channels;
        generation_ = 0;
        total_samples_ = 0;
        played_samples_ = 0.0;
        clock_valid_ = false;
        paused_ = false;
        opened_ = true;
        last_progress_time_ = std::chrono::steady_clock::now();
        stop_requested_.store(false, std::memory_order_release);
        open_count_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    bool write(const AudioBuffer& buffer) override
    {
        if(options_.fail_write || buffer.samples < 0)
        {
            return false;
        }

        std::unique_lock<std::mutex> lock(playback_mutex_);

        if(!opened_ || stop_requested_.load(std::memory_order_acquire) ||
           buffer.sample_rate != sample_rate_ || buffer.channels != channels_)
        {
            return false;
        }

        const double maximum_queued_samples =
            std::max(
                1.0,
                static_cast<double>(sample_rate_) *
                    std::chrono::duration<double>(
                        options_.max_queued_duration).count());

        while(opened_ &&
              !stop_requested_.load(std::memory_order_acquire) &&
              queued_samples_locked() >= maximum_queued_samples)
        {
            playback_cv_.wait_for(lock, std::chrono::milliseconds(1));
        }

        if(!opened_ || stop_requested_.load(std::memory_order_acquire))
        {
            return false;
        }

        generation_ = buffer.generation;
        total_samples_ += static_cast<std::uint64_t>(buffer.samples);
        clock_valid_ = true;
        write_count_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    AudioClockSnapshot clock_snapshot() const override
    {
        std::lock_guard<std::mutex> lock(playback_mutex_);

        AudioClockSnapshot snapshot;
        snapshot.elapsed_seconds = sample_rate_ > 0
            ? current_played_samples_locked() /
                  static_cast<double>(sample_rate_)
            : 0.0;
        snapshot.generation = generation_;
        snapshot.valid = clock_valid_;
        snapshot.paused = paused_;
        return snapshot;
    }

    void close(AudioCloseMode mode) override
    {
        std::unique_lock<std::mutex> lock(playback_mutex_);

        if(mode == AudioCloseMode::Drain)
        {
            while(opened_ &&
                  !stop_requested_.load(std::memory_order_acquire) &&
                  queued_samples_locked() > 0.0)
            {
                playback_cv_.wait_for(lock, std::chrono::milliseconds(1));
            }
        }

        update_played_samples_locked();
        opened_ = false;
        paused_ = true;
        playback_cv_.notify_all();
    }

    void pause() override
    {
        std::lock_guard<std::mutex> lock(playback_mutex_);
        update_played_samples_locked();
        paused_ = true;
    }

    void resume() override
    {
        std::lock_guard<std::mutex> lock(playback_mutex_);
        last_progress_time_ = std::chrono::steady_clock::now();
        paused_ = false;
        playback_cv_.notify_all();
    }

    void reset_for_seek(std::uint64_t generation) override
    {
        std::lock_guard<std::mutex> lock(playback_mutex_);
        generation_ = generation;
        total_samples_ = 0;
        played_samples_ = 0.0;
        clock_valid_ = false;
        last_progress_time_ = std::chrono::steady_clock::now();
        playback_cv_.notify_all();
    }

    bool set_volume(double volume) override
    {
        if(options_.fail_set_volume ||
           !std::isfinite(volume) || volume < 0.0 || volume > 1.0)
        {
            return false;
        }

        volume_.store(volume, std::memory_order_relaxed);
        return true;
    }

    void set_muted(bool muted) override
    {
        muted_.store(muted, std::memory_order_relaxed);
    }

    double volume() const override
    {
        return volume_.load(std::memory_order_relaxed);
    }

    bool muted() const override
    {
        return muted_.load(std::memory_order_relaxed);
    }

    std::size_t open_count() const
    {
        return open_count_.load(std::memory_order_relaxed);
    }

    std::size_t write_count() const
    {
        return write_count_.load(std::memory_order_relaxed);
    }

private:
    double current_played_samples_locked() const
    {
        if(!opened_ || paused_ || sample_rate_ <= 0)
        {
            return played_samples_;
        }

        const double elapsed_seconds =
            std::chrono::duration<double>(
                std::chrono::steady_clock::now() - last_progress_time_).count();
        const double elapsed_samples =
            elapsed_seconds * static_cast<double>(sample_rate_) *
            std::max(options_.playback_rate, 1.0);

        return std::min(
            static_cast<double>(total_samples_),
            played_samples_ + elapsed_samples);
    }

    void update_played_samples_locked()
    {
        played_samples_ = current_played_samples_locked();
        last_progress_time_ = std::chrono::steady_clock::now();
    }

    double queued_samples_locked()
    {
        update_played_samples_locked();
        return std::max(
            0.0,
            static_cast<double>(total_samples_) - played_samples_);
    }

    TestAudioOutputOptions options_;
    mutable std::mutex playback_mutex_;
    std::condition_variable playback_cv_;
    int sample_rate_ = 0;
    int channels_ = 0;
    std::uint64_t generation_ = 0;
    std::uint64_t total_samples_ = 0;
    mutable double played_samples_ = 0.0;
    mutable std::chrono::steady_clock::time_point last_progress_time_{};
    bool opened_ = false;
    bool clock_valid_ = false;
    bool paused_ = false;
    std::atomic<std::size_t> open_count_{0};
    std::atomic<std::size_t> write_count_{0};
    std::atomic<bool> stop_requested_{false};
    std::atomic<double> volume_{1.0};
    std::atomic<bool> muted_{false};
};

struct TestVideoOutputOptions
{
    bool fail_open = false;
    bool fail_render = false;
};

class TestVideoOutput final : public VideoOutput
{
public:
    explicit TestVideoOutput(TestVideoOutputOptions options = {})
        : options_(options)
    {
    }

    bool open(int width, int height) override
    {
        if(options_.fail_open || width <= 0 || height <= 0)
        {
            return false;
        }

        opened_.store(true, std::memory_order_release);
        open_count_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    bool render(const AVFrame&) override
    {
        if(options_.fail_render || !opened_.load(std::memory_order_acquire))
        {
            return false;
        }

        render_count_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    void close() override
    {
        opened_.store(false, std::memory_order_release);
    }

    void set_generation(std::uint64_t generation) override
    {
        generation_.store(generation, std::memory_order_relaxed);
    }

    std::size_t open_count() const
    {
        return open_count_.load(std::memory_order_relaxed);
    }

    std::size_t render_count() const
    {
        return render_count_.load(std::memory_order_relaxed);
    }

    std::uint64_t generation() const
    {
        return generation_.load(std::memory_order_relaxed);
    }

private:
    TestVideoOutputOptions options_;
    std::atomic<bool> opened_{false};
    std::atomic<std::size_t> open_count_{0};
    std::atomic<std::size_t> render_count_{0};
    std::atomic<std::uint64_t> generation_{0};
};

} // namespace miniav::test
