#pragma once

#include "Common/PlayerState.h"

#include <string>

struct PlayerSnapshot
{
    PlayerState state = PlayerState::Idle;

    double position_seconds = 0.0;
    double duration_seconds = 0.0;

    bool duration_known = false;

    std::string error_message;
};