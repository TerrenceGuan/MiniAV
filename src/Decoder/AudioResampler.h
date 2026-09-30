#pragma once
#include "Ffmpeg/FfmpegWrapper.h"
#include "Audio/AudioBuffer.h"
#include <memory>
extern "C"
{
#include <libswresample/swresample.h>
}

enum class ResamplerFlushResult {
    BufferReady, //当前 flush 产生了一块 PCM    buffer != nullptr   调用方应该把它 push 到 AudioQueue   然后继续调用 flush()
    Drained,  //Drained SwrContext 已经没有 PCM flush 正式结束
    Error
};

class AudioResampler
{

public:

    AudioResampler();

    ~AudioResampler() = default;

    bool init(const AVFrame& input_frame);

    std::unique_ptr<AudioBuffer> convert(const AVFrame& frame);

    bool initialized() const;

    ResamplerFlushResult flush(std::unique_ptr<AudioBuffer>& buffer);

    void reset();

private:

    SwrContextPtr swr_context_;

    // 保存输入采样率。
    // flush 阶段已经没有 AVFrame，因此不能再通过 frame->sample_rate 获取。
    int in_sample_rate_ = 0;

    int out_sample_rate_ = 48000;

    AVSampleFormat out_format_ = AV_SAMPLE_FMT_S16;

    int out_channels_ = 2;

};
