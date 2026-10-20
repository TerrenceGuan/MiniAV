#pragma once
#include "AudioBuffer.h"

#include <cstdint>

struct AudioClockSnapshot
{
    // 当前 seek generation 内已经播放的相对时间。
    double elapsed_seconds = 0.0;
    std::uint64_t generation = 0;
    bool valid = false;
    bool paused = false;
};

enum class AudioCloseMode
{
    Drain,      // AudioOutput 已经播放完所有数据，时钟停止。
    Discard     // AudioOutput 丢弃了剩余数据，时钟停止。
};

class AudioOutput
{
public:
    virtual ~AudioOutput() = default;

    virtual void request_stop() = 0;

    virtual bool open(int sample_rate, int channels) = 0;

    virtual bool write(const AudioBuffer& buffer) = 0;

    virtual AudioClockSnapshot clock_snapshot() const = 0;

    virtual void close(AudioCloseMode mode) = 0;

    virtual void pause() = 0;

    virtual void resume() = 0;

    virtual void reset_for_seek(std::uint64_t generation) = 0;

    // volume 范围：[0.0, 1.0]  1.0 = 原始音量，0.0 = 无声
    virtual bool set_volume(double volume) = 0;

    // 静音与音量独立，取消静音后恢复原音量。
    virtual void set_muted(bool muted) = 0;

    virtual double volume() const = 0;

    virtual bool muted() const = 0;
};
