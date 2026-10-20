#include "Media/MediaUtils.h"

// FFmpeg 的时间戳需要结合对应流的 time_base 才能换算成秒。
double timestamp_to_seconds(int64_t timestamp,AVRational time_base)
{
    return timestamp * av_q2d(time_base);
}
