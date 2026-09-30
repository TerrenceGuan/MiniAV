#pragma once

#include <cstddef>

enum class VideoSyncAction
{
    Wait,
    Render,
    Drop
};

enum class VideoSyncZone
{
    Early,
    OnTime,
    SlightlyLate,
    SeverelyLate
};

struct VideoSyncDecision
{
    VideoSyncAction action = VideoSyncAction::Render;

    VideoSyncZone zone = VideoSyncZone::OnTime;

    // video_time - master_time
    //
    // > 0: 视频领先主时钟
    // < 0: 视频落后主时钟
    double diff_seconds = 0.0;

    // 只有 Wait 时有意义。
    // Render / Drop 时为 0。
    double wait_seconds = 0.0;
};

VideoSyncDecision decide_video_sync(
    double video_time_seconds,
    double master_time_seconds,
    double early_threshold_seconds,
    double late_threshold_seconds);

VideoSyncAction apply_video_drop_limit(
    VideoSyncAction requested_action,
    std::size_t consecutive_drops,
    std::size_t max_consecutive_drops);