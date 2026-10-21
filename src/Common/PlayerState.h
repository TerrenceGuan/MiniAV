
#pragma once

enum class PlayerState
{
    Idle,
    Playing,
    Paused,
    Seeking,
    Stopping,
    Stopped,
    Completed,
    Error
};

constexpr const char* player_state_name(PlayerState state) noexcept
{
    switch(state)
    {
    case PlayerState::Idle: return "Idle";
    case PlayerState::Playing: return "Playing";
    case PlayerState::Paused: return "Paused";
    case PlayerState::Seeking: return "Seeking";
    case PlayerState::Stopping: return "Stopping";
    case PlayerState::Stopped: return "Stopped";
    case PlayerState::Completed: return "Completed";
    case PlayerState::Error: return "Error";
    }

    return "Unknown";
}
