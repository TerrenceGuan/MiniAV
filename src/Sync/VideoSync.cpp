#include "Sync/VideoSync.h"

#include <cmath>

VideoSyncDecision decide_video_sync(
    double video_time_seconds,
    double master_time_seconds,
    double early_threshold_seconds,
    double late_threshold_seconds)
{
    VideoSyncDecision decision;

    decision.diff_seconds = video_time_seconds - master_time_seconds;

    constexpr double kComparisonEpsilon = 1e-9;

    if(decision.diff_seconds >
       early_threshold_seconds + kComparisonEpsilon)
    {
        decision.zone = VideoSyncZone::Early;
        decision.action = VideoSyncAction::Wait;
        decision.wait_seconds =
            decision.diff_seconds - early_threshold_seconds;

        return decision;
    }

    if(decision.diff_seconds <
       -late_threshold_seconds - kComparisonEpsilon)
    {
        decision.zone = VideoSyncZone::SeverelyLate;
        decision.action = VideoSyncAction::Drop;
        decision.wait_seconds = 0.0;

        return decision;
    }

    if(decision.diff_seconds < -kComparisonEpsilon)
    {
        decision.zone = VideoSyncZone::SlightlyLate;
        decision.action = VideoSyncAction::Render;
        decision.wait_seconds = 0.0;

        return decision;
    }

    decision.zone = VideoSyncZone::OnTime;
    decision.action = VideoSyncAction::Render;
    decision.wait_seconds = 0.0;

    return decision;
}

VideoSyncAction apply_video_drop_limit(
    VideoSyncAction requested_action,
    std::size_t consecutive_drops,
    std::size_t max_consecutive_drops)
{
    if(requested_action != VideoSyncAction::Drop)
    {
        return requested_action;
    }

    if(consecutive_drops >= max_consecutive_drops)
    {
        return VideoSyncAction::Render;
    }

    return VideoSyncAction::Drop;
}