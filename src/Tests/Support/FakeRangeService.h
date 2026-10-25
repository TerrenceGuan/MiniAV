#pragma once

#include "Media/Http/HttpRangeClient.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include <windows.h>
#include <winhttp.h>

namespace miniav::test {

enum class FakeRangeOutcome { Success, Timeout, Http500, ShortBody, ConnectionError, Forbidden };
struct FakeRangeAttempt {
    std::uint64_t number;
    std::uint64_t first;
    std::uint64_t last;
    std::size_t attempt;
    std::chrono::steady_clock::time_point started;
};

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
    std::map<std::uint64_t, std::vector<FakeRangeOutcome>> outcomes;
    std::map<std::uint64_t, std::uint64_t> reported_totals;
    std::map<std::uint64_t, std::size_t> attempt_counts;
    std::set<std::pair<std::uint64_t, std::size_t>> blocked_attempts;
    std::set<std::pair<std::uint64_t, std::size_t>> released_attempts;
    std::vector<FakeRangeAttempt> attempts;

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
    void release_attempt(std::uint64_t number, std::size_t attempt) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            released_attempts.emplace(number, attempt);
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
        const auto attempt = ++service_->attempt_counts[number];
        service_->requested.push_back(number);
        service_->attempts.push_back({number, first, last, attempt,
                                      std::chrono::steady_clock::now()});
        ++service_->active;
        active_ = true;
        service_->peak_active = std::max(service_->peak_active, service_->active);
        service_->changed.notify_all();
        service_->changed.wait(lock, [&] {
            const bool chunk_released = !service_->blocked.count(number) ||
                                        service_->released.count(number);
            const bool attempt_released =
                !service_->blocked_attempts.count({number, attempt}) ||
                service_->released_attempts.count({number, attempt});
            return cancelled_ || (chunk_released && attempt_released);
        });
        if (cancelled_)
            return {HttpBackendError::Cancelled, {}, 0, {}};
        FakeRangeOutcome outcome = FakeRangeOutcome::Success;
        const auto script = service_->outcomes.find(number);
        if (script != service_->outcomes.end() && attempt <= script->second.size())
            outcome = script->second[attempt - 1];
        if (outcome == FakeRangeOutcome::Timeout)
            return {HttpBackendError::ReadTimeout, {}, 0, {}};
        if (outcome == FakeRangeOutcome::Http500)
            return {HttpBackendError::None, {}, 500, {}};
        if (outcome == FakeRangeOutcome::ConnectionError)
            return {HttpBackendError::TransportError,
                    {ERROR_WINHTTP_CONNECTION_ERROR, std::system_category()}, 0, {}};
        if (outcome == FakeRangeOutcome::Forbidden)
            return {HttpBackendError::None, {}, 403, {}};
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
        const auto expected_length = body_.size();
        if (outcome == FakeRangeOutcome::ShortBody && !body_.empty())
            body_.resize(body_.size() - 1);
        const auto total = service_->reported_totals.count(number)
                               ? service_->reported_totals.at(number) : service_->bytes.size();
        const auto range = "bytes " + std::to_string(first) + "-" +
                           std::to_string(actual_last) + "/" +
                           std::to_string(total);
        return {HttpBackendError::None, {}, 206,
                {{"Content-Range", range}, {"Content-Length", std::to_string(expected_length)}}};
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
