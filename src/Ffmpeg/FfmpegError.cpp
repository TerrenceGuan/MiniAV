#include "Ffmpeg/FfmpegError.h"

extern "C"
{
#include <libavutil/error.h>
}

std::string ffmpeg_error(int error)
{
    char buffer[256];

    av_strerror(error,buffer,sizeof(buffer));

    return buffer;
}
