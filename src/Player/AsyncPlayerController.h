
#pragma once

#include "Player/PlayerSnapshot.h"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

class MediaPipeline;
class PlaybackIoInterrupt;

enum class PlayerCommandType
{
    Open,
    Pause,
    Resume,
    Seek,
    Stop,
    SetVolume,
    SetMuted
};
// PlayerCommand 是提交给 AsyncPlayerController 的命令。
struct PlayerCommand
{
    PlayerCommandType type = PlayerCommandType::Stop;

    std::string filename;
    double seconds = 0.0;

    double volume = 1.0;
    bool muted = false;
};

enum class CommandPhase
{
    None,
    Queued,
    Executing,
    Succeeded,
    Failed,
    Cancelled
};
// CommandStatus 描述了最近一条命令的执行状态。
struct CommandStatus
{
    std::uint64_t id = 0;
    PlayerCommandType type = PlayerCommandType::Stop;
    CommandPhase phase = CommandPhase::None;
    std::string error_message;
};
// AsyncPlayerStatus 描述了 AsyncPlayerController 的整体状态。
struct AsyncPlayerStatus
{
    PlayerSnapshot player;
    CommandStatus command;

    std::size_t pending_commands = 0;

    bool closed = false;
};

class AsyncPlayerController
{
public:
    using PipelineFactory = std::function<std::unique_ptr<MediaPipeline>()>;

    static constexpr std::size_t kMaxPendingCommands = 32;

    AsyncPlayerController();
    explicit AsyncPlayerController(PipelineFactory factory);
    ~AsyncPlayerController();

    AsyncPlayerController(const AsyncPlayerController&) = delete;
    AsyncPlayerController& operator=(const AsyncPlayerController&) = delete;

    bool submit(PlayerCommand command);

    AsyncPlayerStatus status() const;

    void request_close();

private:
    struct QueuedCommand
    {
        std::uint64_t id = 0;
        PlayerCommand command;
    };

    void worker_loop();
    void publish_current_snapshot();

    bool open_pipeline(const std::string& filename);
    bool stop_pipeline();
    bool execute_command(const PlayerCommand& command);
    void finalize_pipeline_if_ready();
    PlayerSnapshot make_player_snapshot() const;

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;

    std::deque<QueuedCommand> commands_;

    PlayerSnapshot latest_snapshot_;
    CommandStatus latest_command_;

    std::uint64_t next_command_id_ = 1;

    bool close_requested_ = false;
    bool closed_ = false;
    bool stop_pending_ = false;
    std::shared_ptr<PlaybackIoInterrupt> active_io_interrupt_;

    // These members are owned by worker_ and are declared before it so they
    // are fully initialized before the thread starts.
    PipelineFactory pipeline_factory_;
    std::unique_ptr<MediaPipeline> pipeline_;
    std::string last_error_;
    double volume_ = 1.0;
    bool muted_ = false;

    std::thread worker_;
};
