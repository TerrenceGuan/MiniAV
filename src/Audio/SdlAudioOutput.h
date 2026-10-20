#pragma once

#include "Audio/AudioOutput.h"

#include <atomic>
#include <cstdint>
#include <mutex>

#include <SDL2/SDL.h>

class SdlAudioOutput : public AudioOutput
{
public:
    SdlAudioOutput() = default;

    ~SdlAudioOutput() override;

    bool open(int sample_rate, int channels) override;

    bool write(const AudioBuffer& buffer) override;

    AudioClockSnapshot clock_snapshot() const override;

    void request_stop() override;

    void close(AudioCloseMode mode) override;

    void pause() override;

    void resume() override;

    void reset_for_seek(std::uint64_t generation) override;

    bool set_volume(double volume) override;
    void set_muted(bool muted) override;

    double volume() const override;
    bool muted() const override;

private:
    bool validate_buffer(const AudioBuffer& buffer) const;

    // 调用方必须持有 mutex_。
    double calculate_clock_seconds_locked() const;

private:
    mutable std::mutex mutex_;

    SDL_AudioDeviceID device_id_ = 0;

    bool audio_subsystem_initialized_ = false;

    int sample_rate_ = 0;

    int channels_ = 0;

    Uint32 max_queued_bytes_ = 0;

    Uint16 device_samples_ = 0;

    //所有成功交给 SDL_QueueAudio 的 sample frame 数
    std::uint64_t total_submitted_samples_ = 0;

    // 仅在 mutex_ 保护下访问，用于限制诊断日志频率。
    std::uint64_t write_count_ = 0;

    //设备关闭以后保留下来的最终 clock
    double frozen_clock_seconds_ = 0.0;

    std::uint64_t clock_generation_ = 0;
    bool paused_ = false;

    static constexpr Uint32 kMaxQueuedDurationMs = 200;

    std::atomic<bool> stop_requested_{false};

    std::atomic<double> volume_{1.0};
    std::atomic<bool> muted_{false};
};
