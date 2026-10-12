
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

// 输入和输出均为本机字节序的 S16 PCM。
// gain 范围为 [0.0, 1.0]。
// 失败时不修改 destination。
inline bool scale_s16_pcm(
    const std::vector<std::uint8_t>& source,
    double gain,
    std::vector<std::uint8_t>& destination)
{
    constexpr std::size_t kSampleBytes = sizeof(std::int16_t);

    if(!std::isfinite(gain) ||
       gain < 0.0 ||
       gain > 1.0 ||
       source.size() % kSampleBytes != 0)
    {
        return false;
    }

    // 用独立缓冲区保留原始输入。
    std::vector<std::uint8_t> result(source.size());

    for(std::size_t offset = 0;
        offset < source.size();
        offset += kSampleBytes)
    {
        std::int16_t sample = 0;

        std::memcpy(
            &sample,
            source.data() + offset,
            kSampleBytes);

        const long scaled = std::lround(
            static_cast<double>(sample) * gain);

        const auto output_sample =
            static_cast<std::int16_t>(
                std::clamp(scaled, -32768L, 32767L));

        std::memcpy(
            result.data() + offset,
            &output_sample,
            kSampleBytes);
    }

    destination = std::move(result);
    return true;
}
