#pragma once
#define __STDC_CONSTANT_MACROS
#include "Common/Status.h"
extern "C"
{
    #include <libavutil/avutil.h>
}

// 将 AVMediaType 转成可读字符串，用于打印流和包的类型。
const char* get_media_type_name(AVMediaType type);

// 使用流的 time_base 将 FFmpeg 时间戳转换成秒。
double timestamp_to_seconds(int64_t timestamp,AVRational time_base);
