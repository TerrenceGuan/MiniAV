#pragma once

#include <algorithm>
#include <chrono>
#include <thread>

namespace miniav::test
{

template<typename Predicate>
bool wait_until(
    Predicate&& predicate,
    std::chrono::milliseconds timeout,
    std::chrono::milliseconds poll_interval =
        std::chrono::milliseconds(1))
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;

    while(true)
    {
        if(predicate())
        {
            return true;
        }

        const auto now = std::chrono::steady_clock::now();

        if(now >= deadline)
        {
            return false;
        }

        const auto remaining = std::chrono::duration_cast<
            std::chrono::milliseconds>(deadline - now);
        std::this_thread::sleep_for(std::min(poll_interval, remaining));
    }
}

} // namespace miniav::test
