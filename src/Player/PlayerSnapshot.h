#pragma once

#include "Common/PlayerState.h"
#include "Media/MediaInfo.h"

#include <optional>
#include <string>


struct PlayerSnapshot
{
    PlayerState state = PlayerState::Idle;

    double position_seconds = 0.0;
    std::optional<double> duration_seconds;

    double volume = 1.0;
    bool muted = false;

    MediaInfo media_info;

    std::string error_message;
};
