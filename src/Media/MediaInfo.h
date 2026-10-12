
#pragma once

#include <string>

struct MediaInfo
{
    bool has_video = false;
    bool has_audio = false;

    std::string video_codec;
    int video_width = 0;
    int video_height = 0;

    std::string audio_codec;
    int audio_sample_rate = 0;
    int audio_channels = 0;
};
