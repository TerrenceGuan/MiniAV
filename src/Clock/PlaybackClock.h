#pragma once

#include <chrono>
#include <mutex>

class PlaybackClock
{
public:
    PlaybackClock() = default;

    // 从指定媒体时间开始运行。
    void start(double media_seconds);

    // 冻结当前媒体时间。
    void pause();

    // 从暂停位置继续推进。
    void resume();

    // 重新把时钟锚定到指定媒体时间。
    // 后续主要用于 seek。
    void reset(double media_seconds);

    // 当前 Clock 不再具有有效时间。
    void invalidate();

    // 返回当前媒体时间。
    double seconds() const;

    bool valid() const;

    bool paused() const;

private:
    using SteadyClock = std::chrono::steady_clock;

    double seconds_locked(SteadyClock::time_point now) const;

private:
    mutable std::mutex mutex_;

    bool valid_ = false;
    bool paused_ = false;

    double anchor_media_seconds_ = 0.0;

    SteadyClock::time_point anchor_steady_time_{};
};