#pragma once

#include <cstddef>

struct QueueMetrics {
    std::size_t current_items = 0;
    std::size_t current_bytes = 0;
    std::size_t peak_items = 0;
    std::size_t peak_bytes = 0;
    double current_duration_seconds = 0.0;
    double peak_duration_seconds = 0.0;
};
