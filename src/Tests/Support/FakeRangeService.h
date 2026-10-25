#pragma once

#include "Media/Http/HttpRangeClient.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace miniav::test {

// 支持逐片门控的并发假执行器。
struct FakeRangeService {
    std::vector<std::uint8_t> bytes;
    std::size_t chunk_bytes = 4;
    std::mutex mutex;
    std::condition_variable changed;
    std::set<std::uint64_t> blocked;
    std::set<std::uint64_t> released;
    std::set<std::uint64_t> fail_404;
    std::set<std::uint64_t> fail_416;
    std::set<std::uint64_t> fail_timeout;
    std::size_t active = 0;
    std::size_t peak_active = 0;
    std::vector<std::uint64_t> requested;

    bool wait_requests(std::size_t count) {
        std::unique_lock<std::mutex> lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(3),
                                [&] { return requested.size() >= count; });
    }
    void release(std::uint64_t number) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            released.insert(number);
        }
        changed.notify_all();
    }
};

class FakeRangeBackend final : public IHttpRangeBackend {
  public:
    explicit FakeRangeBackend(std::shared_ptr<FakeRangeService> service)
        : service_(std::move(service)) {}
    ~FakeRangeBackend() override {
        if (active_) {
            std::lock_guard<std::mutex> lock(service_->mutex);
            --service_->active;
            service_->changed.notify_all();
        }
    }
    HttpBackendOpenResult open(const HttpUrl&, std::uint64_t first, std::uint64_t last,
                               const HttpTimeouts&) override {
        std::unique_lock<std::mutex> lock(service_->mutex);
        const auto number = first / service_->chunk_bytes;
        service_->requested.push_back(number);
        ++service_->active;
        active_ = true;
        service_->peak_active = std::max(service_->peak_active, service_->active);
        service_->changed.notify_all();
        service_->changed.wait(lock, [&] {
            return cancelled_ || !service_->blocked.count(number) ||
                   service_->released.count(number);
        });
        if (cancelled_)
            return {HttpBackendError::Cancelled, {}, 0, {}};
        if (service_->fail_404.count(number))
            return {HttpBackendError::None, {}, 404, {}};
        if (service_->fail_416.count(number))
            return {HttpBackendError::None, {}, 416, {}};
        if (service_->fail_timeout.count(number))
            return {HttpBackendError::ReadTimeout, {}, 0, {}};
        if (first >= service_->bytes.size())
            return {HttpBackendError::None, {}, 416, {}};
        const auto actual_last = std::min<std::uint64_t>(last, service_->bytes.size() - 1);
        body_.assign(service_->bytes.begin() + first,
                     service_->bytes.begin() + actual_last + 1);
        const auto range = "bytes " + std::to_string(first) + "-" +
                           std::to_string(actual_last) + "/" +
                           std::to_string(service_->bytes.size());
        return {HttpBackendError::None, {}, 206,
                {{"Content-Range", range}, {"Content-Length", std::to_string(body_.size())}}};
    }
    HttpBackendReadResult read_some(std::uint8_t* destination, std::size_t capacity) override {
        if (cancelled_)
            return {HttpBackendError::Cancelled, {}, 0, false};
        const auto amount = std::min(capacity, body_.size() - position_);
        if (amount == 0)
            return {HttpBackendError::None, {}, 0, true};
        std::memcpy(destination, body_.data() + position_, amount);
        position_ += amount;
        return {HttpBackendError::None, {}, amount, false};
    }
    void cancel() noexcept override {
        {
            std::lock_guard<std::mutex> lock(service_->mutex);
            cancelled_ = true;
        }
        service_->changed.notify_all();
    }
  private:
    std::shared_ptr<FakeRangeService> service_;
    std::vector<std::uint8_t> body_;
    std::size_t position_ = 0;
    bool active_ = false;
    std::atomic<bool> cancelled_{false};
};

inline HttpBackendFactory fake_range_factory(std::shared_ptr<FakeRangeService> service) {
    return [service] { return std::make_unique<FakeRangeBackend>(service); };
}
}
