#include "Sync/VideoSync.h"
#include "Tests/Support/TestRunner.h"

#include <cmath>
#include <iostream>

namespace
{
bool nearly_equal(double a, double b, double tolerance = 0.000001)
{
    return std::fabs(a - b) <= tolerance;
}

struct SyncTestCase
{
    const char* name;

    double video_time;
    double master_time;

    VideoSyncZone expected_zone;
    VideoSyncAction expected_action;
};

bool test_sync_decisions()
{
    constexpr double kEarlyThreshold = 0.030;
    constexpr double kLateThreshold = 0.100;

    const SyncTestCase cases[] =
    {
        {
            "video clearly early",
            5.120,
            5.000,
            VideoSyncZone::Early,
            VideoSyncAction::Wait
        },
        {
            "video slightly early but inside tolerance",
            5.020,
            5.000,
            VideoSyncZone::OnTime,
            VideoSyncAction::Render
        },
        {
            "perfectly synchronized",
            5.000,
            5.000,
            VideoSyncZone::OnTime,
            VideoSyncAction::Render
        },
        {
            "video slightly late",
            4.960,
            5.000,
            VideoSyncZone::SlightlyLate,
            VideoSyncAction::Render
        },
        {
            "video clearly late",
            4.700,
            5.000,
            VideoSyncZone::SeverelyLate,
            VideoSyncAction::Drop
        },
        {
            "exactly at early threshold",
            5.030,
            5.000,
            VideoSyncZone::OnTime,
            VideoSyncAction::Render
        },
        {
            "exactly at late threshold",
            4.900,
            5.000,
            VideoSyncZone::SlightlyLate,
            VideoSyncAction::Render
        },
        {
            "large positive diff",
            100.0,
            0.0,
            VideoSyncZone::Early,
            VideoSyncAction::Wait
        },
        {
            "large negative diff",
            0.0,
            100.0,
            VideoSyncZone::SeverelyLate,
            VideoSyncAction::Drop
        }
    };

    for(const auto& test : cases)
    {
        const VideoSyncDecision decision =
            decide_video_sync(
                test.video_time,
                test.master_time,
                kEarlyThreshold,
                kLateThreshold);

        if(decision.zone != test.expected_zone)
        {
            std::cerr
                << test.name
                << ": unexpected sync zone\n";

            return false;
        }

        if(decision.action != test.expected_action)
        {
            std::cerr
                << test.name
                << ": unexpected sync action\n";

            return false;
        }
    }

    return true;
}

bool test_wait_duration()
{
    constexpr double kEarlyThreshold = 0.030;
    constexpr double kLateThreshold = 0.100;

    const VideoSyncDecision decision =
        decide_video_sync(
            5.120,
            5.000,
            kEarlyThreshold,
            kLateThreshold);

    if(decision.action != VideoSyncAction::Wait)
    {
        std::cerr << "wait duration: expected Wait\n";
        return false;
    }

    // diff = 0.120
    // threshold = 0.030
    // suggested wait = 0.090
    if(!nearly_equal(decision.wait_seconds, 0.090))
    {
        std::cerr
            << "wait duration: unexpected wait="
            << decision.wait_seconds
            << '\n';

        return false;
    }

    return true;
}

bool test_consecutive_drop_limit()
{
    constexpr std::size_t kMaxConsecutiveDrops = 5;

    for(std::size_t consecutive = 0;
        consecutive < kMaxConsecutiveDrops;
        ++consecutive)
    {
        const VideoSyncAction action =
            apply_video_drop_limit(
                VideoSyncAction::Drop,
                consecutive,
                kMaxConsecutiveDrops);

        if(action != VideoSyncAction::Drop)
        {
            std::cerr
                << "drop limit: expected Drop at consecutive="
                << consecutive
                << '\n';

            return false;
        }
    }

    const VideoSyncAction limited_action =
        apply_video_drop_limit(
            VideoSyncAction::Drop,
            kMaxConsecutiveDrops,
            kMaxConsecutiveDrops);

    if(limited_action != VideoSyncAction::Render)
    {
        std::cerr
            << "drop limit: expected forced Render at limit\n";

        return false;
    }

    const VideoSyncAction normal_render =
        apply_video_drop_limit(
            VideoSyncAction::Render,
            kMaxConsecutiveDrops,
            kMaxConsecutiveDrops);

    if(normal_render != VideoSyncAction::Render)
    {
        std::cerr
            << "drop limit: normal Render should remain Render\n";

        return false;
    }

    return true;
}
}

int main()
{
    const miniav::test::TestCase tests[] = {
        {"sync decisions", test_sync_decisions},
        {"wait duration", test_wait_duration},
        {"consecutive drop limit", test_consecutive_drop_limit}
    };

    return miniav::test::run_test_cases("VideoSync", tests);
}

//ctest --test-dir build-windows-ucrt64 -R "^video_sync$" --output-on-failure
