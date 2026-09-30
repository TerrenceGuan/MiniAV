#include "Decoder/AudioResampler.h"
#include "Common/Logger.h"
#include "Ffmpeg/FfmpegError.h"

#include <cstdint>
#include <limits>

#include <libavformat/avformat.h>
#include <libavutil/mathematics.h>
#include <libavutil/samplefmt.h>
#include <libavutil/version.h>
#include <libswresample/swresample.h>

AudioResampler::AudioResampler()
{

}

bool AudioResampler::initialized() const
{
    return static_cast<bool>(swr_context_);
}

bool AudioResampler::init(const AVFrame& inputFrame)
{
    SwrContextPtr context;

#if LIBAVUTIL_VERSION_MAJOR >= 57

    AVChannelLayout outLayout = AV_CHANNEL_LAYOUT_STEREO;

    SwrContext* raw_context = nullptr;

    int ret = swr_alloc_set_opts2(
        &raw_context,
        &outLayout,
        out_format_,
        out_sample_rate_,
        &inputFrame.ch_layout,
        static_cast<AVSampleFormat>(inputFrame.format),
        inputFrame.sample_rate,
        0,
        nullptr
    );

    context.reset(raw_context);

    if(ret < 0)
    {
        LOG_ERROR("swr_alloc_set_opts2 failed: " + ffmpeg_error(ret));
        return false;
    }
#else

    context.reset (
        swr_alloc_set_opts(
            nullptr,
            av_get_default_channel_layout(outChannels_),
            outFormat_,
            outSampleRate_,
            av_get_default_channel_layout(input_frame.channels),
            static_cast<AVSampleFormat>(input_frame.format),
            input_frame.sample_rate,
            0,
            nullptr
        )
    );

#endif

    if(!context)
    {
        LOG_ERROR("Failed to allocate SwrContext");
        return false;
    }

    const int initResult = swr_init(context.get());

    if(initResult < 0)
    {
        LOG_ERROR("swr_init failed: " + ffmpeg_error(initResult));

        return false;
    }

    in_sample_rate_ = inputFrame.sample_rate;

    swr_context_ = std::move(context);

    LOG_INFO("AudioResampler initialized");

    return true;
}

std::unique_ptr<AudioBuffer> AudioResampler::convert(const AVFrame& frame)
{
    if(!swr_context_)
    {
        return nullptr;
    }

    if(frame.sample_rate <= 0 || frame.nb_samples <= 0)
    {
        LOG_ERROR("Invalid audio frame");

        return nullptr;
    }

    int64_t delay = swr_get_delay(swr_context_.get(), frame.sample_rate);

    int64_t maxSamples64 = av_rescale_rnd(delay + frame.nb_samples, out_sample_rate_, frame.sample_rate, AV_ROUND_UP);

    if(maxSamples64 <= 0 || maxSamples64 > std::numeric_limits<int>::max())
    {
        LOG_ERROR("Invalid resampler output sample count");

        return nullptr;
    }

    int maxSamples = static_cast<int>(maxSamples64);


    int bytesPerSample = av_get_bytes_per_sample(out_format_);

    if(bytesPerSample <= 0)
    {
        LOG_ERROR("Invalid output sample format");

        return nullptr;
    }

    std::size_t maxBytes =   //总字节 = 采样数 × 声道数 × 每个采样字节大小
        static_cast<std::size_t>(maxSamples) *
        static_cast<std::size_t>(out_channels_) *
        static_cast<std::size_t>(bytesPerSample);   //每个采样字节大小



    auto buffer = std::make_unique<AudioBuffer>();

    buffer->data.resize(maxBytes);

    uint8_t* outputPlanes[] =
        {
            buffer->data.data()
        };

    const uint8_t** inputPlanes = const_cast<const uint8_t**>(frame.extended_data);

    int convertedSamples = swr_convert(
        swr_context_.get(),
        outputPlanes,
        maxSamples,
        inputPlanes,
        frame.nb_samples
    );

    if(convertedSamples < 0)
    {
        LOG_ERROR("swr_convert failed");  //重采样失败

        return nullptr;
    }
    // actualBytes真正有效音频字节数。
    std::size_t actualBytes =
        static_cast<std::size_t>(convertedSamples) *
        static_cast<std::size_t>(out_channels_) *
        static_cast<std::size_t>(bytesPerSample);

    //buffer 填充数据元
    buffer->data.resize(actualBytes);
    buffer->sample_rate = out_sample_rate_;
    buffer->channels = out_channels_;
    buffer->samples = convertedSamples;

    return buffer;
}


ResamplerFlushResult AudioResampler::flush(std::unique_ptr<AudioBuffer>& buffer)
{
    buffer.reset();

    if(!swr_context_.get() || in_sample_rate_ <= 0)
    {
        LOG_ERROR("AudioResampler flush called before initialization");

        return ResamplerFlushResult::Error;
    }

    int64_t delay = swr_get_delay(swr_context_.get(), in_sample_rate_);

    if (delay <= 0)
    {
        return ResamplerFlushResult::Drained;
    }

    int64_t maxSamples64 = av_rescale_rnd(delay, out_sample_rate_, in_sample_rate_, AV_ROUND_UP);

    if(maxSamples64 <= 0 || maxSamples64 > std::numeric_limits<int>::max())
    {
        LOG_ERROR("Invalid resampler flush sample count");

        return ResamplerFlushResult::Error;
    }

    int maxSamples = static_cast<int>(maxSamples64);

    int bytesPerSample = av_get_bytes_per_sample(out_format_);

    if(bytesPerSample <= 0)
    {
        LOG_ERROR("Invalid output sample format");

        return ResamplerFlushResult::Error;
    }

    std::size_t maxBytes =
        static_cast<std::size_t>(maxSamples) *
        static_cast<std::size_t>(out_channels_) *
        static_cast<std::size_t>(bytesPerSample);

    auto output = std::make_unique<AudioBuffer>();

    output->data.resize(maxBytes);

    uint8_t* outputPlanes[] =
    {
        output->data.data()
    };

    int convertedSamples = swr_convert(swr_context_.get(), outputPlanes, maxSamples, nullptr, 0);

    if(convertedSamples < 0)
    {
        LOG_ERROR("swr_convert flush failed");

        return ResamplerFlushResult::Error;
    }

    if(convertedSamples == 0)
    {
        return ResamplerFlushResult::Drained;
    }

    std::size_t actualBytes =
        static_cast<std::size_t>(convertedSamples) *
        static_cast<std::size_t>(out_channels_) *
        static_cast<std::size_t>(bytesPerSample);

    output->data.resize(actualBytes);
    output->sample_rate = out_sample_rate_;
    output->channels = out_channels_;
    output->samples = convertedSamples;

    buffer = std::move(output);

    return ResamplerFlushResult::BufferReady;
}

void AudioResampler::reset()
{
    swr_context_.reset();
    in_sample_rate_ = 0;

    LOG_INFO("AudioResampler reset");
}