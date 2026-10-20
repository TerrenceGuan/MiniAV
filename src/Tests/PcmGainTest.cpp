#define SDL_MAIN_HANDLED

#include "Audio/PcmGain.h"
#include "Audio/SdlAudioOutput.h"
#include "Tests/Support/TestRunner.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <vector>

namespace
{

std::vector<std::uint8_t> encode_samples(const std::vector<std::int16_t>& samples)
{
    std::vector<std::uint8_t> data(
        samples.size() * sizeof(std::int16_t));

    if(!data.empty())
    {
        std::memcpy(data.data(), samples.data(), data.size());
    }

    return data;
}

std::vector<std::int16_t> decode_samples(
    const std::vector<std::uint8_t>& data)
{
    std::vector<std::int16_t> samples(
        data.size() / sizeof(std::int16_t));

    if(!data.empty())
    {
        std::memcpy(samples.data(), data.data(), data.size());
    }

    return samples;
}

bool expect_scaled(
    const char* name,
    const std::vector<std::int16_t>& input,
    double gain,
    const std::vector<std::int16_t>& expected)
{
    const auto source = encode_samples(input);
    const auto original = source;

    std::vector<std::uint8_t> output;

    if(!scale_s16_pcm(source, gain, output))
    {
        std::cerr << name << ": scaling failed\n";
        return false;
    }

    if(source != original)
    {
        std::cerr << name << ": input was modified\n";
        return false;
    }

    if(decode_samples(output) != expected)
    {
        std::cerr << name << ": incorrect PCM values\n";
        return false;
    }

    return true;
}

bool test_pcm_values()
{
    const std::vector<std::int16_t> input = {
        10000, -10000, 32767, -32768, 1, -1
    };

    return
        expect_scaled(
            "full volume",
            input,
            1.0,
            input) &&

        expect_scaled(
            "half volume",
            input,
            0.5,
            {5000, -5000, 16384, -16384, 1, -1}) &&

        expect_scaled(
            "zero volume",
            input,
            0.0,
            {0, 0, 0, 0, 0, 0}) &&

        expect_scaled(
            "empty buffer",
            {},
            0.5,
            {}) &&

        expect_scaled(
            "rounding",
            {3, -3, 2, -2},
            0.5,
            {2, -2, 1, -1});
}

bool test_invalid_inputs()
{
    const auto source =
        encode_samples({10000, -10000});

    const std::vector<double> invalid_gains = {
        -0.1,
        1.1,
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity()
    };

    for(double gain : invalid_gains)
    {
        std::vector<std::uint8_t> output{0xAA};

        if(scale_s16_pcm(source, gain, output))
        {
            std::cerr << "Invalid gain was accepted\n";
            return false;
        }

        if(output != std::vector<std::uint8_t>{0xAA})
        {
            std::cerr << "Invalid input changed output\n";
            return false;
        }
    }

    std::vector<std::uint8_t> output{0xBB};

    if(scale_s16_pcm({0x01}, 0.5, output))
    {
        std::cerr << "Odd PCM byte count accepted\n";
        return false;
    }

    return output == std::vector<std::uint8_t>{0xBB};
}

bool test_volume_and_mute()
{
    SdlAudioOutput audio;

    if(audio.volume() != 1.0 || audio.muted())
    {
        return false;
    }

    if(!audio.set_volume(0.5))
    {
        return false;
    }

    audio.set_muted(true);

    if(audio.volume() != 0.5 || !audio.muted())
    {
        return false;
    }

    // 与 write() 相同的有效 gain 选择规则。
    const double muted_gain =
        audio.muted() ? 0.0 : audio.volume();

    if(!expect_scaled(
           "muted",
           {10000, -10000},
           muted_gain,
           {0, 0}))
    {
        return false;
    }

    audio.set_muted(false);

    if(audio.muted() || audio.volume() != 0.5)
    {
        return false;
    }

    if(!expect_scaled(
           "unmuted",
           {10000, -10000},
           audio.volume(),
           {5000, -5000}))
    {
        return false;
    }

    if(audio.set_volume(-0.1) ||
       audio.set_volume(1.1) ||
       audio.set_volume(
           std::numeric_limits<double>::quiet_NaN()) ||
       audio.set_volume(
           std::numeric_limits<double>::infinity()))
    {
        return false;
    }

    // 非法操作不能覆盖之前保存的音量。
    return audio.volume() == 0.5;
}

} // namespace

int main()
{
    const miniav::test::TestCase tests[] = {
        {"PCM sample scaling", test_pcm_values},
        {"invalid PCM gain inputs", test_invalid_inputs},
        {"volume and mute", test_volume_and_mute}
    };

    return miniav::test::run_test_cases("PCM gain", tests);
}
