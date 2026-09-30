#pragma once
#include "Ffmpeg/FfmpegWrapper.h"

class PacketSink
{
public:
    virtual ~PacketSink() = default;

    virtual void on_packet(AVPacketPtr packet) = 0;

};
