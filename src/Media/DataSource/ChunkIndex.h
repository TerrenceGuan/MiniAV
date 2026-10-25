#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// 分片范围，末尾为闭区间。
struct ChunkRange {
    std::uint64_t number = 0;
    std::uint64_t first = 0;
    std::uint64_t last = 0;
    std::size_t length = 0;
};

// 下载和提交状态。
enum class ChunkState { Pending, Downloading, Ready, Committing, Committed, Failed };

// 有界窗口记录。
struct ChunkRecord {
    std::uint64_t number = 0;
    ChunkState state = ChunkState::Pending;
    std::uint64_t generation = 0;
};

// 只保存窗口和在途分片的索引；调用方串行访问。
class ChunkIndex {
  public:
    ChunkIndex(std::uint64_t total, std::size_t chunk_bytes, std::size_t capacity,
               std::size_t workers, std::size_t max_entries, std::uint64_t generation);

    std::uint64_t count() const noexcept { return count_; }
    std::size_t entry_limit() const noexcept { return entry_limit_; }
    std::size_t entry_count() const noexcept { return records_.size(); }
    std::size_t peak_entries() const noexcept { return peak_entries_; }
    ChunkRange range(std::uint64_t number) const;
    ChunkState state(std::uint64_t number) const noexcept;
    bool claim(std::uint64_t number);
    bool transition(std::uint64_t number, ChunkState from, ChunkState to);
    void prune(std::uint64_t base, std::uint64_t end);
    bool fully_resident(std::uint64_t number, std::uint64_t generation,
                        std::uint64_t base, std::uint64_t end) const;

  private:
    ChunkRecord* find(std::uint64_t number) noexcept;
    const ChunkRecord* find(std::uint64_t number) const noexcept;

    std::uint64_t total_;
    std::size_t chunk_bytes_;
    std::uint64_t count_;
    std::size_t entry_limit_;
    std::uint64_t generation_;
    std::vector<ChunkRecord> records_;
    std::size_t peak_entries_ = 0;
};
