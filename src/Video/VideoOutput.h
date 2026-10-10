#pragma once

#include "Ffmpeg/FfmpegWrapper.h"

#include <cstdint>

class VideoOutput
{
public:
    virtual ~VideoOutput() = default;

    // 根据首帧尺寸创建视频输出资源。
    virtual bool open(int width, int height) = 0;

    // 只借用 AVFrame，不接管 ownership。
    virtual bool render(const AVFrame& frame) = 0;

    virtual bool render(const AVFrame& frame,std::uint64_t generation)
    {
        (void)generation;
        return render(frame);
    }

    // 释放视频输出资源。
    virtual void close() = 0;

    virtual void set_generation(std::uint64_t generation)
    {
        (void)generation;
    }
};