#pragma once
#include "Common/Status.h"
#include "Ffmpeg/FfmpegWrapper.h"

#include <functional>

class AudioDecoder
{
public:
    AudioDecoder();

    ~AudioDecoder();

    using FrameCallback = std::function<void(AVFramePtr)>;

    DecoderStatus open(const AVCodecParameters * codec_parameters);

    DecodeResult decode(const AVPacket& packet, FrameCallback callback);

    bool flush(FrameCallback callback);

    bool reset();
private:

    AVCodecContextPtr codec_context_;
};
