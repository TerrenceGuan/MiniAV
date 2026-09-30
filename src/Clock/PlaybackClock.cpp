#include "Clock/PlaybackClock.h"

void PlaybackClock::start(double media_seconds)
{
    std::lock_guard<std::mutex> lock(mutex_);

    anchor_media_seconds_ = media_seconds;
    anchor_steady_time_ = SteadyClock::now();

    valid_ = true;
    paused_ = false;
}

void PlaybackClock::pause()
{
    std::lock_guard<std::mutex> lock(mutex_);

    if(!valid_ || paused_)
    {
        return;
    }

    const auto now = SteadyClock::now();

    // 把已经过去的系统时间折算进媒体时间，
    // 然后重新建立锚点。
    anchor_media_seconds_ = seconds_locked(now);
    anchor_steady_time_ = now;

    paused_ = true;
}

void PlaybackClock::resume()
{
    std::lock_guard<std::mutex> lock(mutex_);

    if(!valid_ || !paused_)
    {
        return;
    }

    // 暂停期间过去的真实时间不能计入媒体时间，
    // 所以恢复时重新记录系统时间锚点。
    anchor_steady_time_ = SteadyClock::now();

    paused_ = false;
}

void PlaybackClock::reset(double media_seconds)
{
    std::lock_guard<std::mutex> lock(mutex_);

    anchor_media_seconds_ = media_seconds;
    anchor_steady_time_ = SteadyClock::now();

    valid_ = true;
}

void PlaybackClock::invalidate()
{
    std::lock_guard<std::mutex> lock(mutex_);

    valid_ = false;
    paused_ = false;

    anchor_media_seconds_ = 0.0;
    anchor_steady_time_ = SteadyClock::time_point{};
}

double PlaybackClock::seconds() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    if(!valid_)
    {
        return 0.0;
    }

    return seconds_locked(SteadyClock::now());
}

bool PlaybackClock::valid() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    return valid_;
}

bool PlaybackClock::paused() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    return valid_ && paused_;
}

double PlaybackClock::seconds_locked(SteadyClock::time_point now) const
{
    if(paused_)
    {
        return anchor_media_seconds_;
    }

    const std::chrono::duration<double> elapsed =
        now - anchor_steady_time_;

    return anchor_media_seconds_ + elapsed.count();
}