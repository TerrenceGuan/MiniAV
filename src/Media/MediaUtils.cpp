#include "Media/MediaUtils.h"

// 将 FFmpeg 的媒体类型枚举转成便于输出阅读的名称。
const char* get_media_type_name(AVMediaType type)
{
    switch(type)
    {
        case AVMEDIA_TYPE_VIDEO:
            return "Video";

        case AVMEDIA_TYPE_AUDIO:
            return "Audio";

        default:
            return "Unknown";
    }
}

// FFmpeg 的时间戳需要结合对应流的 time_base 才能换算成秒。
double timestamp_to_seconds(int64_t timestamp,AVRational time_base)
{
    return timestamp * av_q2d(time_base);
}
