#pragma once

#include "Common/Status.h"
#include "Ffmpeg/FfmpegWrapper.h"

#include <functional>
#include <string>

class FfmpegDecoder
{
public:
    using FrameCallback = std::function<void(AVFramePtr)>;

    explicit FfmpegDecoder(std::string name);

    DecoderStatus open(const AVCodecParameters* codec_parameters);
    DecodeResult decode(const AVPacket& packet, FrameCallback callback);
    bool flush(FrameCallback callback);
    bool reset();

private:
    std::string name_;
    AVCodecContextPtr codec_context_;
};
