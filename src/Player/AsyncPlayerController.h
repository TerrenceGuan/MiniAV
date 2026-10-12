
#pragma once

#include "Player/PlayerController.h"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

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

struct PlayerCommand
{
    PlayerCommandType type = PlayerCommandType::Stop;

    std::string filename;
    double seconds = 0.0;

    double volume = 1.0;
    bool muted = false;
};
//最近一条命令执行得怎么样
enum class CommandPhase
{
    None,
    Queued,
    Executing,
    Succeeded,
    Failed,
    Cancelled
};

struct CommandStatus
{
    std::uint64_t id = 0;
    PlayerCommandType type = PlayerCommandType::Stop;
    CommandPhase phase = CommandPhase::None;
    std::string error_message;
};

struct AsyncPlayerStatus
{
    PlayerSnapshot player;
    CommandStatus command;

    std::size_t pending_commands = 0;

    bool close_requested = false;
    bool closed = false;
};

class AsyncPlayerController
{
public:
    static constexpr std::size_t kMaxPendingCommands = 32;

    AsyncPlayerController();
    explicit AsyncPlayerController(PlayerController::PipelineFactory factory);
    ~AsyncPlayerController();

    AsyncPlayerController(const AsyncPlayerController&) = delete;
    AsyncPlayerController& operator=(const AsyncPlayerController&) = delete;

    bool submit(PlayerCommand command);

    PlayerSnapshot snapshot() const;
    AsyncPlayerStatus status() const;

    std::size_t pending_command_count() const;

    void request_close();
    bool closed() const;

private:
    struct QueuedCommand
    {
        std::uint64_t id = 0;
        PlayerCommand command;
    };

    void worker_loop();
    void publish_snapshot(const PlayerSnapshot& snapshot);

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;

    std::deque<QueuedCommand> commands_;

    PlayerSnapshot latest_snapshot_;
    CommandStatus latest_command_;

    std::uint64_t next_command_id_ = 1;

    bool close_requested_ = false;
    bool closed_ = false;
    //pipeline_factory_ 必须在 worker_ 前面声明，以保证工作线程启动之前，Factory 已经完成初始化。
    PlayerController::PipelineFactory pipeline_factory_;

    std::thread worker_;
};
