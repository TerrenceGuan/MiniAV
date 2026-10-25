#include "Media/DataSource/ChunkIndex.h"
#include "Media/DataSource/HttpChunkScheduler.h"
#include "Tests/Support/TestRunner.h"

#include <cstdint>
#include <limits>
#include <iostream>
#include <stdexcept>

namespace {
bool ranges_and_tail() {
    ChunkIndex index(10, 4, 8, 2, 8, 1);
    const auto first = index.range(0);
    const auto last = index.range(2);
    return index.count() == 3 && first.first == 0 && first.last == 3 &&
           last.first == 8 && last.last == 9 && last.length == 2;
}

bool claim_and_residency() {
    ChunkIndex index(100, 4, 8, 2, 8, 7);
    if (!index.claim(0) || index.claim(0) ||
        !index.transition(0, ChunkState::Downloading, ChunkState::Ready) ||
        index.fully_resident(0, 7, 0, 4) ||
        !index.transition(0, ChunkState::Ready, ChunkState::Committing) ||
        !index.transition(0, ChunkState::Committing, ChunkState::Committed) ||
        !index.fully_resident(0, 7, 0, 4) || index.fully_resident(0, 8, 0, 4) ||
        index.fully_resident(0, 7, 1, 4))
        return false;
    index.prune(1, 4);
    return index.entry_count() == 0 && index.peak_entries() == 1;
}

bool huge_file_bounded() {
    ChunkIndex index(static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()),
                     1, 8, 2, 12, 1);
    if (index.count() != static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) ||
        index.entry_count() != 0 || index.entry_limit() != 12)
        return false;
    for (std::uint64_t i = 0; i < 12; ++i)
        if (!index.claim(i))
            return false;
    return !index.claim(12) && index.peak_entries() == 12;
}

bool rejects_bad_configuration() {
    try {
        ChunkIndex invalid(10, 1, 8, 2, 11, 1);
        return false;
    } catch (const std::invalid_argument&) {}
    try {
        ChunkIndex invalid(0, 4, 8, 2, 8, 1);
        return false;
    } catch (const std::invalid_argument&) {}
    try {
        ChunkIndex invalid(10, 4, 8, 2, 8, 1);
        invalid.range(3);
        return false;
    } catch (const std::out_of_range&) {}
    return true;
}

bool default_budget() {
    const HttpDataSourceConfig config;
    ChunkIndex index(1024U * 1024U * 1024U, config.chunk_bytes,
                     config.ring.capacity, config.download_workers,
                     config.max_index_entries, 1);
    std::cout << "[ INDEX ] C=" << config.ring.capacity << " H="
              << config.ring.high_watermark << " L=" << config.ring.low_watermark
              << " S=" << config.chunk_bytes << " W=" << config.download_workers
              << " M=" << index.entry_limit() << " record_bytes="
              << sizeof(ChunkRecord) << '\n';
    return index.entry_limit() == 20 && index.entry_count() == 0 &&
           config.ring.capacity + config.download_workers * config.chunk_bytes ==
               9U * 1024U * 1024U;
}
}

int main() {
    const miniav::test::TestCase tests[] = {
        {"ranges_and_tail", ranges_and_tail},
        {"claim_and_residency", claim_and_residency},
        {"huge_file_bounded", huge_file_bounded},
        {"rejects_bad_configuration", rejects_bad_configuration},
        {"default_budget", default_budget}};
    return miniav::test::run_test_cases("chunk_index", tests);
}
