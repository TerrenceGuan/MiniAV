#include "Media/DataSource/ChunkIndex.h"

#include <algorithm>
#include <limits>
#include <stdexcept>

ChunkIndex::ChunkIndex(std::uint64_t total, std::size_t chunk_bytes, std::size_t capacity,
                       std::size_t workers, std::size_t max_entries, std::uint64_t generation)
    : total_(total), chunk_bytes_(chunk_bytes), count_(0), entry_limit_(0),
      generation_(generation) {
    if (total == 0 || chunk_bytes == 0 || capacity == 0 || chunk_bytes > capacity ||
        workers == 0 || workers > 8 || chunk_bytes > 8U * 1024U * 1024U ||
        total > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        throw std::invalid_argument("invalid chunk configuration");
    const auto window = capacity / chunk_bytes + (capacity % chunk_bytes != 0);
    if (window > std::numeric_limits<std::size_t>::max() - workers - 2)
        throw std::invalid_argument("chunk index budget overflow");
    entry_limit_ = window + workers + 2;
    if (entry_limit_ > max_entries)
        throw std::invalid_argument("chunk index budget exceeded");
    count_ = 1 + (total - 1) / chunk_bytes;
    records_.reserve(entry_limit_);
}

ChunkRange ChunkIndex::range(std::uint64_t number) const {
    if (number >= count_)
        throw std::out_of_range("chunk number");
    const auto first = number * chunk_bytes_;
    const auto length = static_cast<std::size_t>(
        std::min<std::uint64_t>(chunk_bytes_, total_ - first));
    return {number, first, first + length - 1, length};
}

ChunkRecord* ChunkIndex::find(std::uint64_t number) noexcept {
    for (auto& item : records_)
        if (item.number == number)
            return &item;
    return nullptr;
}

const ChunkRecord* ChunkIndex::find(std::uint64_t number) const noexcept {
    for (const auto& item : records_)
        if (item.number == number)
            return &item;
    return nullptr;
}

ChunkState ChunkIndex::state(std::uint64_t number) const noexcept {
    if (const auto* item = find(number))
        return item->state;
    return ChunkState::Pending;
}

bool ChunkIndex::claim(std::uint64_t number) {
    if (number >= count_ || find(number) || records_.size() == entry_limit_)
        return false;
    records_.push_back({number, ChunkState::Downloading, generation_});
    peak_entries_ = std::max(peak_entries_, records_.size());
    return true;
}

bool ChunkIndex::transition(std::uint64_t number, ChunkState from, ChunkState to) {
    auto* item = find(number);
    if (!item || item->state != from)
        return false;
    item->state = to;
    return true;
}

void ChunkIndex::prune(std::uint64_t base, std::uint64_t end) {
    records_.erase(std::remove_if(records_.begin(), records_.end(), [&](const auto& item) {
                       if (item.state != ChunkState::Committed)
                           return false;
                       const auto part = range(item.number);
                       return part.first < base || part.last >= end;
                   }), records_.end());
}

bool ChunkIndex::fully_resident(std::uint64_t number, std::uint64_t generation,
                                std::uint64_t base, std::uint64_t end) const {
    const auto* item = find(number);
    if (!item || item->state != ChunkState::Committed || item->generation != generation ||
        number >= count_)
        return false;
    const auto part = range(number);
    return part.first >= base && part.last < end;
}
