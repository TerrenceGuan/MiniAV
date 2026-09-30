#pragma once

#include <vector>
#include <cstdint>

struct AudioBuffer
{
    std::vector<uint8_t> data;

    int sample_rate = 48000;
    int channels = 2;
    int samples = 0;

    std::uint64_t generation = 0;
};
