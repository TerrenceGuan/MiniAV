#pragma once

#include "Ffmpeg/FfmpegWrapper.h"

#include <libavutil/pixfmt.h>

namespace miniav::test
{

inline AVFramePtr make_yuv420p_frame(
    int width = 16,
    int height = 16,
    int alignment = 32)
{
    auto frame = make_frame();

    if(!frame)
    {
        return nullptr;
    }

    frame->format = AV_PIX_FMT_YUV420P;
    frame->width = width;
    frame->height = height;

    if(av_frame_get_buffer(frame.get(), alignment) < 0)
    {
        return nullptr;
    }

    return frame;
}

} // namespace miniav::test
