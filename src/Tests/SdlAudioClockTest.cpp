#define SDL_MAIN_HANDLED

#include "Audio/AudioBuffer.h"
#include "Audio/SdlAudioOutput.h"
#include "Tests/Support/TestRunner.h"
#include "Tests/Support/TestWait.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <thread>

namespace
{

using namespace std::chrono_literals;

AudioBuffer make_buffer(
    int samples,
    int sample_rate,
    std::uint64_t generation)
{
    AudioBuffer buffer;
    buffer.sample_rate = sample_rate;
    buffer.channels = 1;
    buffer.samples = samples;
    buffer.generation = generation;
    buffer.data.resize(
        static_cast<std::size_t>(samples) * sizeof(std::int16_t));
    return buffer;
}

bool test_clock_progress_pause_seek_and_drain()
{
    constexpr int kSampleRate = 8000;
    SdlAudioOutput output;

    if(!output.open(kSampleRate, 1))
    {
        std::cerr << "SDL dummy audio device did not open\n";
        return false;
    }

    const AudioClockSnapshot initial = output.clock_snapshot();

    if(initial.valid || initial.generation != 0 || initial.paused ||
       initial.elapsed_seconds != 0.0)
    {
        output.close(AudioCloseMode::Discard);
        return false;
    }

    if(!output.write(make_buffer(kSampleRate * 2, kSampleRate, 0)))
    {
        output.close(AudioCloseMode::Discard);
        return false;
    }

    if(!miniav::test::wait_until(
           [&output]()
           {
               return output.clock_snapshot().elapsed_seconds > 0.03;
           },
           2s,
           5ms))
    {
        output.close(AudioCloseMode::Discard);
        std::cerr << "SDL audio clock did not advance\n";
        return false;
    }

    output.pause();
    const AudioClockSnapshot paused = output.clock_snapshot();
    std::this_thread::sleep_for(100ms);
    const AudioClockSnapshot still_paused = output.clock_snapshot();

    if(!paused.valid || !paused.paused || !still_paused.paused ||
       std::abs(still_paused.elapsed_seconds - paused.elapsed_seconds) > 0.02)
    {
        output.close(AudioCloseMode::Discard);
        std::cerr << "SDL audio clock advanced while paused\n";
        return false;
    }

    output.resume();

    if(!miniav::test::wait_until(
           [&output, paused]()
           {
               const auto clock = output.clock_snapshot();
               return !clock.paused &&
                      clock.elapsed_seconds > paused.elapsed_seconds + 0.03;
           },
           2s,
           5ms))
    {
        output.close(AudioCloseMode::Discard);
        std::cerr << "SDL audio clock did not resume\n";
        return false;
    }

    output.reset_for_seek(7);
    const AudioClockSnapshot reset = output.clock_snapshot();

    if(reset.valid || reset.generation != 7 || reset.elapsed_seconds != 0.0)
    {
        output.close(AudioCloseMode::Discard);
        std::cerr << "SDL audio clock seek reset was incorrect\n";
        return false;
    }

    if(!output.write(make_buffer(kSampleRate / 10, kSampleRate, 7)))
    {
        output.close(AudioCloseMode::Discard);
        return false;
    }

    output.close(AudioCloseMode::Drain);
    const AudioClockSnapshot drained = output.clock_snapshot();
    std::this_thread::sleep_for(50ms);
    const AudioClockSnapshot frozen = output.clock_snapshot();

    return drained.valid && drained.paused && drained.generation == 7 &&
           drained.elapsed_seconds >= 0.08 &&
           drained.elapsed_seconds <= 0.12 &&
           std::abs(frozen.elapsed_seconds - drained.elapsed_seconds) < 0.001;
}

bool test_discard_freezes_current_progress()
{
    constexpr int kSampleRate = 8000;
    SdlAudioOutput output;

    if(!output.open(kSampleRate, 1) ||
       !output.write(make_buffer(kSampleRate * 2, kSampleRate, 0)))
    {
        output.close(AudioCloseMode::Discard);
        return false;
    }

    if(!miniav::test::wait_until(
           [&output]()
           {
               return output.clock_snapshot().elapsed_seconds > 0.03;
           },
           2s,
           5ms))
    {
        output.close(AudioCloseMode::Discard);
        return false;
    }

    const double before_close = output.clock_snapshot().elapsed_seconds;
    output.close(AudioCloseMode::Discard);
    const AudioClockSnapshot discarded = output.clock_snapshot();
    std::this_thread::sleep_for(50ms);
    const AudioClockSnapshot frozen = output.clock_snapshot();

    return discarded.valid && discarded.paused &&
           discarded.elapsed_seconds >= before_close &&
           discarded.elapsed_seconds < 2.0 &&
           std::abs(frozen.elapsed_seconds - discarded.elapsed_seconds) < 0.001;
}

}

int main()
{
    const miniav::test::TestCase tests[] = {
        {"clock progress pause seek and drain", test_clock_progress_pause_seek_and_drain},
        {"discard freezes current progress", test_discard_freezes_current_progress}
    };

    return miniav::test::run_test_cases("SDL audio clock", tests);
}
