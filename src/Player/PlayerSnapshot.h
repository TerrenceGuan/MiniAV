#pragma once

#include "Common/PlayerState.h"
#include "Media/MediaInfo.h"

#include <string>


struct PlayerSnapshot
{
    PlayerState state = PlayerState::Idle;

    double position_seconds = 0.0;
    double duration_seconds = 0.0;

    bool duration_known = false;

    double volume = 1.0;
    bool muted = false;

    MediaInfo media_info;
    bool media_info_valid = false;

    std::string error_message;
};