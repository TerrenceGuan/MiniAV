#include "Clock/PlaybackClock.h"
#include "Tests/Support/TestRunner.h"

#include <chrono>
#include <cmath>
#include <iostream>
#include <thread>

namespace
{
bool nearly_equal(double a, double b, double tolerance)
{
    return std::fabs(a - b) <= tolerance;
}

bool test_start_advances()
{
    PlaybackClock clock;

    clock.start(5.0);

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const double now = clock.seconds();

    if(now < 5.05 || now > 5.30)
    {
        std::cerr << "start advances: unexpected clock value: "
                  << now << '\n';
        return false;
    }

    return true;
}

bool test_pause_freezes()
{
    PlaybackClock clock;

    clock.start(2.0);

    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    clock.pause();

    const double before = clock.seconds();

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const double after = clock.seconds();

    if(!nearly_equal(before, after, 0.01))
    {
        std::cerr << "pause freezes: clock advanced while paused: "
                  << before << " -> " << after << '\n';
        return false;
    }

    return true;
}

bool test_resume_continues()
{
    PlaybackClock clock;

    clock.start(1.0);

    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    clock.pause();

    const double paused_value = clock.seconds();

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    clock.resume();

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const double resumed_value = clock.seconds();

    if(resumed_value < paused_value + 0.05)
    {
        std::cerr << "resume continues: clock did not advance after resume\n";
        return false;
    }

    return true;
}

bool test_reset_changes_media_time()
{
    PlaybackClock clock;

    clock.start(1.0);

    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    clock.reset(10.0);

    const double now = clock.seconds();

    if(now < 9.95 || now > 10.20)
    {
        std::cerr << "reset changes media time: unexpected value: "
                  << now << '\n';
        return false;
    }

    return true;
}

bool test_invalidate()
{
    PlaybackClock clock;

    clock.start(3.0);

    clock.invalidate();

    if(clock.valid())
    {
        std::cerr << "invalidate: clock still valid\n";
        return false;
    }

    if(clock.seconds() != 0.0)
    {
        std::cerr << "invalidate: expected 0 clock value\n";
        return false;
    }

    return true;
}
}

int main()
{
    const miniav::test::TestCase tests[] = {
        {"start advances", test_start_advances},
        {"pause freezes", test_pause_freezes},
        {"resume continues", test_resume_continues},
        {"reset changes media time", test_reset_changes_media_time},
        {"invalidate", test_invalidate}
    };

    return miniav::test::run_test_cases("PlaybackClock", tests);
}
