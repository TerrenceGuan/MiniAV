#include "Media/DataSource/ByteRingBuffer.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

ByteRingBuffer::ByteRingBuffer(ByteRingBufferConfig config)
    : config_(config), bytes_([&] {
          if (config.capacity == 0 || config.low_watermark >= config.high_watermark ||
              config.high_watermark > config.capacity ||
              config.capacity > std::numeric_limits<std::uint64_t>::max()) {
              throw std::invalid_argument("invalid byte ring buffer capacity or watermarks");
          }
          return config.capacity;
      }()) {}

ByteRingStatus ByteRingBuffer::state_result_locked(std::uint64_t generation) const noexcept {
    if (state_ == State::Cancelled)
        return ByteRingStatus::Cancelled;
    if (generation != generation_)
        return ByteRingStatus::Stale;
    if (state_ == State::Finished)
        return ByteRingStatus::Finished;
    if (state_ == State::Failed)
        return ByteRingStatus::Error;
    return ByteRingStatus::Ok;
}

bool ByteRingBuffer::has_room_locked(std::size_t size) const noexcept {
    return size <= config_.capacity - static_cast<std::size_t>(end_ - read_);
}

void ByteRingBuffer::update_backpressure_locked() noexcept {
    const auto unread = static_cast<std::size_t>(end_ - read_);
    if (production_paused_) {
        if (unread <= config_.low_watermark)
            production_paused_ = false;
    } else if (unread >= config_.high_watermark) {
        production_paused_ = true;
    }
}

void ByteRingBuffer::notify_all() noexcept {
    readable_.notify_all();
    writable_.notify_all();
    production_allowed_.notify_all();
}

ByteRingStatus ByteRingBuffer::wait_for_production(std::uint64_t generation) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (auto status = state_result_locked(generation); status != ByteRingStatus::Ok)
        return status;
    if (production_paused_) {
        ++producer_waiters_;
        production_allowed_.wait(lock, [&] {
            return state_result_locked(generation) != ByteRingStatus::Ok || !production_paused_;
        });
        --producer_waiters_;
    }
    return state_result_locked(generation);
}

ByteRingStatus ByteRingBuffer::commit(std::uint64_t generation, std::uint64_t offset,
                                      const std::uint8_t* data, std::size_t size) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (auto status = state_result_locked(generation); status != ByteRingStatus::Ok)
        return status;
    if (!data || size == 0)
        return ByteRingStatus::InvalidArgument;
    if (size > config_.capacity)
        return ByteRingStatus::TooLarge;
    if (offset != end_)
        return ByteRingStatus::InvalidOffset;
    if (size > std::numeric_limits<std::uint64_t>::max() - offset)
        return ByteRingStatus::OffsetOverflow;

    if (!has_room_locked(size)) {
        ++write_waiters_;
        writable_.wait(lock, [&] {
            return state_result_locked(generation) != ByteRingStatus::Ok || offset != end_ ||
                   has_room_locked(size);
        });
        --write_waiters_;
    }
    if (auto status = state_result_locked(generation); status != ByteRingStatus::Ok)
        return status;
    if (offset != end_)
        return ByteRingStatus::InvalidOffset;

    const auto resident = static_cast<std::size_t>(end_ - base_);
    if (size > config_.capacity - resident)
        base_ += size - (config_.capacity - resident);

    const auto physical = static_cast<std::size_t>(end_ % config_.capacity);
    const auto first = std::min(size, config_.capacity - physical);
    std::memcpy(bytes_.data() + physical, data, first);
    if (first < size)
        std::memcpy(bytes_.data(), data + first, size - first);
    end_ += size;
    peak_resident_bytes_ = std::max(peak_resident_bytes_, static_cast<std::size_t>(end_ - base_));
    peak_unread_bytes_ = std::max(peak_unread_bytes_, static_cast<std::size_t>(end_ - read_));
    update_backpressure_locked();
    lock.unlock();
    readable_.notify_all();
    // end 已变化，同偏移等待者需要重新检查提交资格。
    writable_.notify_all();
    return ByteRingStatus::Ok;
}

ByteRingReadResult ByteRingBuffer::read(std::uint64_t generation, std::uint8_t* destination,
                                        std::size_t capacity) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (state_ == State::Cancelled)
        return {ByteRingStatus::Cancelled, 0, {}};
    if (generation != generation_)
        return {ByteRingStatus::Stale, 0, {}};
    if (!destination || capacity == 0)
        return {ByteRingStatus::InvalidArgument, 0, {}};

    if (read_ == end_ && state_ == State::Open) {
        ++read_waiters_;
        readable_.wait(lock, [&] {
            return state_ != State::Open || generation != generation_ || read_ != end_;
        });
        --read_waiters_;
    }
    if (state_ == State::Cancelled)
        return {ByteRingStatus::Cancelled, 0, {}};
    if (generation != generation_)
        return {ByteRingStatus::Stale, 0, {}};
    if (read_ == end_) {
        if (state_ == State::Finished)
            return {ByteRingStatus::Eof, 0, {}};
        if (state_ == State::Failed)
            return {ByteRingStatus::Error, 0, failure_};
    }

    const auto amount = std::min(capacity, static_cast<std::size_t>(end_ - read_));
    const auto physical = static_cast<std::size_t>(read_ % config_.capacity);
    const auto first = std::min(amount, config_.capacity - physical);
    std::memcpy(destination, bytes_.data() + physical, first);
    if (first < amount)
        std::memcpy(destination + first, bytes_.data(), amount - first);
    read_ += amount;
    update_backpressure_locked();
    lock.unlock();
    writable_.notify_all();
    production_allowed_.notify_all();
    return {ByteRingStatus::Data, amount, {}};
}

ByteRingStatus ByteRingBuffer::finish(std::uint64_t generation) {
    std::unique_lock<std::mutex> lock(mutex_);
    const auto status = state_result_locked(generation);
    if (status == ByteRingStatus::Finished)
        return ByteRingStatus::Ok;
    if (status != ByteRingStatus::Ok)
        return status;
    state_ = State::Finished;
    lock.unlock();
    notify_all();
    return ByteRingStatus::Ok;
}

ByteRingStatus ByteRingBuffer::fail(std::uint64_t generation, std::error_code error) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (auto status = state_result_locked(generation); status != ByteRingStatus::Ok)
        return status;
    state_ = State::Failed;
    failure_ = error ? error : std::make_error_code(std::errc::io_error);
    lock.unlock();
    notify_all();
    return ByteRingStatus::Ok;
}

ByteRingResetResult ByteRingBuffer::reset(std::uint64_t new_offset) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (state_ == State::Cancelled)
        return {ByteRingStatus::Cancelled, generation_};
    if (generation_ == std::numeric_limits<std::uint64_t>::max())
        return {ByteRingStatus::OffsetOverflow, generation_};
    ++generation_;
    base_ = read_ = end_ = new_offset;
    state_ = State::Open;
    failure_.clear();
    production_paused_ = false;
    const auto new_generation = generation_;
    lock.unlock();
    notify_all();
    return {ByteRingStatus::Ok, new_generation};
}

ByteRingResetResult ByteRingBuffer::reposition_if_resident(std::uint64_t first,
                                                            std::uint64_t last,
                                                            std::uint64_t target) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (state_ == State::Cancelled)
        return {ByteRingStatus::Cancelled, generation_};
    if (generation_ == std::numeric_limits<std::uint64_t>::max())
        return {ByteRingStatus::OffsetOverflow, generation_};
    if (state_ == State::Failed || first > last || target < first || target > last ||
        first < base_ || last >= end_)
        return {ByteRingStatus::InvalidOffset, generation_};
    ++generation_;
    read_ = target;
    state_ = State::Open;
    failure_.clear();
    production_paused_ = static_cast<std::size_t>(end_ - read_) >= config_.high_watermark;
    peak_unread_bytes_ = std::max(peak_unread_bytes_, static_cast<std::size_t>(end_ - read_));
    const auto generation = generation_;
    lock.unlock();
    notify_all();
    return {ByteRingStatus::Ok, generation};
}

ByteRingResetResult ByteRingBuffer::reposition_at_end(std::uint64_t offset) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (state_ == State::Cancelled)
        return {ByteRingStatus::Cancelled, generation_};
    if (generation_ == std::numeric_limits<std::uint64_t>::max())
        return {ByteRingStatus::OffsetOverflow, generation_};
    if (state_ == State::Failed || end_ != offset)
        return {ByteRingStatus::InvalidOffset, generation_};
    ++generation_;
    read_ = end_;
    state_ = State::Open;
    failure_.clear();
    production_paused_ = false;
    const auto generation = generation_;
    lock.unlock();
    notify_all();
    return {ByteRingStatus::Ok, generation};
}

ByteRingStatus ByteRingBuffer::skip_to(std::uint64_t generation, std::uint64_t target) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (state_ == State::Cancelled)
        return ByteRingStatus::Cancelled;
    if (generation != generation_)
        return ByteRingStatus::Stale;
    if (target < read_)
        return ByteRingStatus::InvalidOffset;
    if (target >= end_ && state_ == State::Open) {
        ++read_waiters_;
        readable_.wait(lock, [&] {
            return state_ != State::Open || generation != generation_ || target < end_;
        });
        --read_waiters_;
    }
    if (state_ == State::Cancelled)
        return ByteRingStatus::Cancelled;
    if (generation != generation_)
        return ByteRingStatus::Stale;
    if (target >= end_)
        return state_ == State::Failed ? ByteRingStatus::Error : ByteRingStatus::Finished;
    if (target < base_)
        return ByteRingStatus::InvalidOffset;
    read_ = target;
    update_backpressure_locked();
    lock.unlock();
    writable_.notify_all();
    production_allowed_.notify_all();
    return ByteRingStatus::Ok;
}

void ByteRingBuffer::cancel() noexcept {
    std::unique_lock<std::mutex> lock(mutex_);
    state_ = State::Cancelled;
    base_ = read_ = end_;
    production_paused_ = false;
    lock.unlock();
    notify_all();
}

ByteRingBufferStats ByteRingBuffer::stats() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return {generation_,
            base_,
            read_,
            end_,
            static_cast<std::size_t>(end_ - base_),
            static_cast<std::size_t>(end_ - read_),
            static_cast<std::size_t>(read_ - base_),
            peak_resident_bytes_,
            peak_unread_bytes_,
            read_waiters_,
            write_waiters_,
            producer_waiters_,
            production_paused_};
}
