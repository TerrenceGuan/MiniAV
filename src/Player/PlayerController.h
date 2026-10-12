
#pragma once

#include "Player/PlayerSnapshot.h"


#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <functional>

class MediaPipeline;

class PlayerController
{
public:

    using PipelineFactory = std::function<std::unique_ptr<MediaPipeline>()>;
    PlayerController();
    explicit PlayerController(PipelineFactory factory);

    ~PlayerController();

    PlayerController(const PlayerController&) = delete;
    PlayerController& operator=(const PlayerController&) = delete;

    bool open(const std::string& filename);
    bool pause();
    bool resume();
    bool seek(double seconds);
    bool stop();

    bool set_volume(double volume);
    void set_muted(bool muted);

    double volume() const;
    bool muted() const;

    PlayerSnapshot snapshot() const;

private:
    // 调用前必须持有 controller_mutex_。
    bool stop_locked();

private:
    mutable std::mutex controller_mutex_;

    // Controller 独占播放会话。
    std::unique_ptr<MediaPipeline> pipeline_;

    // 负责等待当前播放会话自然结束。
    std::thread wait_thread_;

    std::string last_error_;

    PipelineFactory pipeline_factory_;

    double volume_ = 1.0;
    bool muted_ = false;
};
