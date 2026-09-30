#pragma once
#include "Common/Status.h"
#include "Ffmpeg/FfmpegWrapper.h"

#include <functional>

class VideoDecoder
{
public:
    // 创建 VideoDecoder 对象，此时还不初始化具体解码器资源。
    VideoDecoder();

    // 销毁 VideoDecoder 对象，并释放已经创建的解码器上下文。
    ~VideoDecoder();

    // 解码器输出一帧 AVFrame 时调用；回调接收 frame 后需要负责释放。
    using FrameCallback = std::function<void(AVFramePtr)>;

    // 根据视频流的编码参数初始化解码器，并返回具体初始化状态。
    DecoderStatus open(const AVCodecParameters * codec_parameters);

    // 将一个压缩视频包送入解码器，并尝试取出一帧解码后的原始视频帧。
    DecodeResult decode(const AVPacket& packet, FrameCallback callback);

    bool flush(FrameCallback callback);

    // Seek 后丢弃解码器内部属于旧时间线的缓存数据。
    bool reset();

private:

    // FFmpeg 的解码器上下文，保存解码器状态、编码参数以及解码过程中需要的内部缓存。
    AVCodecContextPtr codec_context_;
};
