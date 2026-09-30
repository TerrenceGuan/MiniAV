#include "DummyAudioOutput.h"
#include "Common/Logger.h"

#include <cstddef>
#include <cstdint>
#include <string>

bool DummyAudioOutput::open(int sample_rate,int channels)
{
    if(sample_rate <= 0 || channels <= 0)
    {
        LOG_ERROR("Invalid audio output format");

        return false;
    }

    if(opened_)
    {
        return sample_rate == sample_rate_ && channels == channels_;
    }

    sample_rate_ = sample_rate;

    channels_ = channels;

    bufferCount_ = 0;

    totalSamples_.store(0, std::memory_order_relaxed);

    totalBytes_ = 0;

    opened_ = true;

    LOG_INFO(
        "DummyAudioOutput opened: sample_rate=" +
        std::to_string(sample_rate_) +
        ", channels=" +
        std::to_string(channels_)
    );

    return true;
}

bool DummyAudioOutput::write(const AudioBuffer& buffer)
{
    if(!opened_)
    {
        LOG_ERROR("DummyAudioOutput is not opened");

        return false;
    }

    if(buffer.sample_rate != sample_rate_ || buffer.channels != channels_ || buffer.samples < 0)
    {
        LOG_ERROR("Invalid AudioBuffer format");

        return false;
    }

    /*
        当前 AudioResampler 输出固定为 S16。

        一个 sample 在每个 channel 上占 sizeof(int16_t) 字节。

        总字节：
        samples × channels × 2
    */
    std::size_t expectedBytes =
        static_cast<std::size_t>(buffer.samples) *
        static_cast<std::size_t>(buffer.channels) *
        sizeof(std::int16_t);

    if(buffer.data.size() != expectedBytes)
    {
        LOG_ERROR("Invalid PCM buffer size");

        return false;
    }

    ++bufferCount_;

    totalSamples_.fetch_add(static_cast<std::uint64_t>(buffer.samples),std::memory_order_relaxed);

    totalBytes_ += static_cast<std::uint64_t>(buffer.data.size());

    return true;
}

void DummyAudioOutput::request_stop()
{
    // Dummy output never blocks, so there is nothing to interrupt.
}

void DummyAudioOutput::close(AudioCloseMode)
{
    if(!opened_)
    {
        return;
    }

    LOG_INFO(
        "DummyAudioOutput closed: buffers=" + std::to_string(bufferCount_) +
        ", samples=" + std::to_string(totalSamples_.load(std::memory_order_relaxed)) +
        ", bytes=" + std::to_string(totalBytes_)
    );

    opened_ = false;
}

double DummyAudioOutput::clock_seconds() const
{
    if(sample_rate_ <= 0)
    {
        return 0.0;
    }

    const std::uint64_t samples = totalSamples_.load(std::memory_order_relaxed);

    return static_cast<double>(samples) / static_cast<double>(sample_rate_);
}

bool DummyAudioOutput::clock_started() const
{
    return totalSamples_.load(std::memory_order_relaxed) > 0;
}

void DummyAudioOutput::pause()
{
}

void DummyAudioOutput::resume()
{
}

void DummyAudioOutput::reset_for_seek()
{
}