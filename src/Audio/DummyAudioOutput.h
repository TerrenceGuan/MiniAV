#pragma once

#include "AudioOutput.h"

#include <atomic>
#include <cstdint>

class DummyAudioOutput : public AudioOutput
{
public:

    DummyAudioOutput() = default;

    ~DummyAudioOutput() override = default;

    bool open(int sample_rate, int channels) override;

    bool write(const AudioBuffer& buffer) override;

    double clock_seconds() const override;

    void request_stop() override;

    void close(AudioCloseMode mode) override;

    bool clock_started() const override;

    void pause() override;

    void resume() override;

    void reset_for_seek() override;

private:

    bool opened_ = false;

    int sample_rate_ = 0;

    int channels_ = 0;

    std::uint64_t bufferCount_ = 0;

    std::atomic<std::uint64_t> totalSamples_{0};

    std::uint64_t totalBytes_ = 0;
};
