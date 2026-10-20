#pragma once
#define __STDC_CONSTANT_MACROS
extern "C"
{
    #include <libavutil/avutil.h>
}

// 使用流的 time_base 将 FFmpeg 时间戳转换成秒。
double timestamp_to_seconds(int64_t timestamp,AVRational time_base);
