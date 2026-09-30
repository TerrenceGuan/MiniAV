#pragma once
#include "AudioBuffer.h"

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

    virtual double clock_seconds() const = 0;

    virtual bool clock_started() const = 0;

    virtual void close(AudioCloseMode mode) = 0;

    virtual void pause() = 0;

    virtual void resume() = 0;

    virtual void reset_for_seek() = 0;
};
