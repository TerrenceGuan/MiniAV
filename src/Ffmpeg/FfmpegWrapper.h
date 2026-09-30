#pragma once
extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
}
#include <memory>

//FFmpeg 是 C API，MiniAV 是 C++ 项目。把 FFmpeg 的裸资源包装成 C++ 可以自动管理的资源。


//AVPacket 自动释放

struct AVPacketDeleter
{
    void operator()(AVPacket* packet) const
    {
        if(packet)
        {
            av_packet_free(&packet);
        }
    }
};

using AVPacketPtr = std::unique_ptr<AVPacket, AVPacketDeleter>;

inline AVPacketPtr make_packet()
{
    return AVPacketPtr(av_packet_alloc());
}

//AVFrame 自动释放

struct AVFrameDeleter
{
    void operator()(AVFrame* frame) const
    {
        if(frame)
        {
            av_frame_free(&frame);
            //为什么删除函数参数是 &frame？ FFmpeg 这类 free API 一般不仅需要释放对象，还会释放资源+把传入的指针置空
        }
    }
};

using AVFramePtr = std::unique_ptr<AVFrame, AVFrameDeleter>;

inline AVFramePtr make_frame()
{
    return AVFramePtr(av_frame_alloc());
}

//AVCodecContext

struct AVCodecContextDeleter
{
    void operator()(AVCodecContext* ctx) const
    {
        if(ctx)
        {
            avcodec_free_context(&ctx);
        }
    }
};

using AVCodecContextPtr = std::unique_ptr<AVCodecContext,AVCodecContextDeleter>;

inline AVCodecContextPtr make_codec_context(const AVCodec* codec)
{
    return AVCodecContextPtr(
        avcodec_alloc_context3(codec)
    );
}

//AVFormatContext
struct AVFormatContextDeleter
{
    void operator()(AVFormatContext* ctx) const
    {
        if(ctx)
        {
            avformat_close_input(&ctx);
        }
    }
};

using AVFormatContextPtr = std::unique_ptr<AVFormatContext,AVFormatContextDeleter>;

inline AVFormatContextPtr make_format_context()
{
    AVFormatContext* ctx = nullptr;

    return AVFormatContextPtr(ctx);
}


struct SwrContextDeleter
{
    void operator()(SwrContext* context) const
    {
        if(context)
        {
            swr_free(&context);
        }
    }
};

using SwrContextPtr = std::unique_ptr<SwrContext, SwrContextDeleter>;