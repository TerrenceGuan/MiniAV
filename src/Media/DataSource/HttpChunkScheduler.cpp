#include "Media/DataSource/HttpChunkScheduler.h"

#include <algorithm>
#include <array>
#include <climits>
#include <limits>
#include <stdexcept>
#include <utility>
#include <windows.h>
#include <winhttp.h>

namespace {
constexpr std::size_t no_client = std::numeric_limits<std::size_t>::max();

bool valid_config(const HttpDataSourceConfig& config) {
    if (config.ring.capacity == 0 || config.ring.low_watermark >= config.ring.high_watermark ||
        config.ring.high_watermark > config.ring.capacity || config.chunk_bytes == 0 ||
        config.chunk_bytes > config.ring.capacity || config.chunk_bytes > 8U * 1024U * 1024U ||
        config.download_workers < 1 || config.download_workers > 8 ||
        config.timeouts.connect.count() <= 0 || config.timeouts.read.count() <= 0 ||
        config.timeouts.connect.count() > INT_MAX || config.timeouts.read.count() > INT_MAX ||
        config.timeouts.total.count() != 0 ||
        config.retry.max_retries > 16 ||
        config.retry.initial_backoff.count() <= 0 ||
        config.retry.max_backoff < config.retry.initial_backoff ||
        config.retry.max_backoff.count() > 60000 ||
        config.retry.consecutive_failure_limit == 0 ||
        config.retry.consecutive_failure_limit > 64 ||
        config.chunk_bytes > std::numeric_limits<std::size_t>::max() / config.download_workers)
        return false;
    const auto window = config.ring.capacity / config.chunk_bytes +
                        (config.ring.capacity % config.chunk_bytes != 0);
    return window <= std::numeric_limits<std::size_t>::max() - config.download_workers - 2 &&
           window + config.download_workers + 2 <= config.max_index_entries &&
           config.ring.capacity <= std::numeric_limits<std::size_t>::max() -
                                       config.chunk_bytes * config.download_workers;
}

std::error_code failure_code(const HttpChunkFailure& failure) {
    if (failure.error == HttpRangeError::None)
        return {};
    if (failure.system_error)
        return failure.system_error;
    if (failure.error == HttpRangeError::ConnectTimeout ||
        failure.error == HttpRangeError::ReadTimeout)
        return std::make_error_code(std::errc::timed_out);
    if (failure.error == HttpRangeError::NotFound)
        return std::make_error_code(std::errc::no_such_file_or_directory);
    if (failure.error == HttpRangeError::RangeNotSatisfiable)
        return std::make_error_code(std::errc::result_out_of_range);
    if (failure.error == HttpRangeError::InvalidUrl ||
        failure.error == HttpRangeError::InvalidRequest)
        return std::make_error_code(std::errc::invalid_argument);
    return std::make_error_code(std::errc::io_error);
}

HttpChunkFailure make_failure(const ChunkRange& range, const HttpRangeResult& result) {
    return {result.error, result.http_status, result.transport_error,
            range.number, range.first, range.last};
}
}

HttpFailureClass classify_http_failure(HttpRangeError error, int http_status,
                                       const std::error_code& system_error) noexcept {
    switch (error) {
    case HttpRangeError::None:
        return HttpFailureClass::Success;
    case HttpRangeError::Cancelled:
        return HttpFailureClass::Cancelled;
    case HttpRangeError::ConnectTimeout:
    case HttpRangeError::ReadTimeout:
    case HttpRangeError::ShortBody:
        return HttpFailureClass::Retryable;
    case HttpRangeError::UnexpectedHttpStatus:
        return http_status >= 500 && http_status <= 599 ? HttpFailureClass::Retryable
                                                        : HttpFailureClass::Permanent;
    case HttpRangeError::TransportError:
        return system_error.category() == std::system_category() &&
                       system_error.value() == ERROR_WINHTTP_CONNECTION_ERROR
                   ? HttpFailureClass::Retryable : HttpFailureClass::Permanent;
    default:
        return HttpFailureClass::Permanent;
    }
}

void HttpDataSourceConfig::validate() const {
    if (!valid_config(*this))
        throw std::invalid_argument("invalid HTTP data source configuration");
}

HttpChunkScheduler::HttpChunkScheduler(ByteRingBuffer& ring, HttpDataSourceConfig config,
                                       HttpBackendFactory backend_factory,
                                       WorkerLauncher launcher)
    : ring_(ring), config_(config), backend_factory_(std::move(backend_factory)),
      launcher_(launcher ? std::move(launcher) :
                WorkerLauncher([](std::function<void()> run) { return std::thread(std::move(run)); })) {
    config_.validate();
    slots_.resize(config_.download_workers);
    clients_.reserve(config_.download_workers);
    workers_.reserve(config_.download_workers);
}

HttpChunkScheduler::~HttpChunkScheduler() { cancel(); }

std::chrono::milliseconds HttpChunkScheduler::retry_delay(std::size_t failed_attempt) const noexcept {
    auto delay = config_.retry.initial_backoff;
    for (std::size_t i = 1; i < failed_attempt && delay < config_.retry.max_backoff; ++i)
        delay = std::min(config_.retry.max_backoff, delay * 2);
    return delay;
}

bool HttpChunkScheduler::wait_backoff(State expected, std::size_t failed_attempt) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (state_ != expected)
        return false;
    const auto deadline = std::chrono::steady_clock::now() + retry_delay(failed_attempt);
    ++stats_.retry_waiters;
    changed_.wait_until(lock, deadline, [this, expected] { return state_ != expected; });
    --stats_.retry_waiters;
    return state_ == expected;
}

HttpChunkScheduler::AttemptDisposition
HttpChunkScheduler::on_attempt_failure_locked(HttpChunkFailure& failure) noexcept {
    if (state_ != State::Active && state_ != State::Opening)
        return AttemptDisposition::Aborted;
    const auto category = classify_http_failure(failure.error, failure.http_status,
                                                failure.system_error);
    if (category == HttpFailureClass::Cancelled) {
        failure.terminal_reason = HttpTerminalReason::Internal;
    } else if (category == HttpFailureClass::Permanent) {
        failure.terminal_reason = HttpTerminalReason::Permanent;
    } else if (category == HttpFailureClass::Retryable) {
        ++stats_.retryable_failures;
        ++stats_.consecutive_failures_current;
        stats_.consecutive_failures_peak = std::max(stats_.consecutive_failures_peak,
                                                    stats_.consecutive_failures_current);
        // 连续失败阈值优先于同次达到的单片次数上限。
        if (stats_.consecutive_failures_current >= config_.retry.consecutive_failure_limit)
            failure.terminal_reason = HttpTerminalReason::ConsecutiveLimit;
        else if (failure.attempts > config_.retry.max_retries)
            failure.terminal_reason = HttpTerminalReason::RetryExhausted;
        else
            return AttemptDisposition::Retry;
    } else {
        failure.terminal_reason = HttpTerminalReason::Internal;
    }
    record_failure_locked(failure);
    return AttemptDisposition::Terminal;
}

bool HttpChunkScheduler::open(const std::string& url) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != State::New)
            return false;
        state_ = State::Opening;
        opening_ = true;
    }
    bool success = false;
    try {
        if (url.empty()) {
            publish_failure({HttpRangeError::InvalidUrl, 0, {}, 0, 0, 0, 0,
                             HttpTerminalReason::Permanent}, no_client);
        } else {
            for (std::size_t i = 0; i < config_.download_workers; ++i) {
                auto client = backend_factory_ ?
                    std::make_unique<HttpRangeClient>(backend_factory_) :
                    std::make_unique<HttpRangeClient>();
                std::lock_guard<std::mutex> lock(mutex_);
                if (state_ == State::Cancelled)
                    break;
                clients_.push_back(std::move(client));
            }
            bool ready = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                ready = state_ == State::Opening && clients_.size() == config_.download_workers;
            }
            if (ready) {
                const ChunkRange first{0, 0, static_cast<std::uint64_t>(config_.chunk_bytes - 1),
                                       config_.chunk_bytes};
                HttpRangeRequest request;
                request.url = url;
                request.first_byte = first.first;
                request.last_byte = first.last;
                request.max_body_bytes = config_.chunk_bytes;
                request.timeouts = config_.timeouts;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    stats_.slots_in_use = stats_.slots_peak = 1;
                    stats_.reserved_body_bytes = stats_.reserved_body_peak = config_.chunk_bytes;
                    stats_.logical_claims = 1;
                }
                HttpRangeResult result;
                bool request_succeeded = false;
                std::size_t attempts_made = 0;
                for (std::size_t attempt = 1; ; ++attempt) {
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        if (state_ != State::Opening)
                            break;
                        ++stats_.active_gets;
                        ++stats_.issued;
                        if (attempt > 1)
                            ++stats_.retry_attempts;
                        update_peaks();
                    }
                    attempts_made = attempt;
                    result = clients_[0]->get(request);
                    AttemptDisposition disposition = AttemptDisposition::Aborted;
                    HttpChunkFailure attempt_failure;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        --stats_.active_gets;
                        if (state_ == State::Opening && result.error == HttpRangeError::None) {
                            request_succeeded = true;
                        } else if (state_ == State::Opening) {
                            attempt_failure = make_failure(first, result);
                            attempt_failure.attempts = attempt;
                            disposition = on_attempt_failure_locked(attempt_failure);
                        }
                    }
                    if (request_succeeded)
                        break;
                    if (disposition == AttemptDisposition::Terminal) {
                        signal_failure(attempt_failure, no_client);
                        break;
                    }
                    if (disposition != AttemptDisposition::Retry ||
                        !wait_backoff(State::Opening, attempt))
                        break;
                }
                if (!request_succeeded) {
                    // 失败或取消已经由尝试裁决；不发布第二个错误。
                } else if (result.response.total_size == 0 ||
                           result.response.total_size >
                               static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                    publish_failure({HttpRangeError::ContentRangeMismatch, result.http_status,
                                     {}, 0, first.first, first.last, attempts_made,
                                     HttpTerminalReason::Permanent}, no_client);
                } else {
                    const auto total = result.response.total_size;
                    auto index = std::make_unique<ChunkIndex>(total, config_.chunk_bytes,
                                                               config_.ring.capacity,
                                                               config_.download_workers,
                                                               config_.max_index_entries,
                                                               generation_);
                    const auto actual = index->range(0);
                    if (result.response.first_byte != actual.first ||
                        result.response.last_byte != actual.last ||
                        result.response.body.size() != actual.length) {
                        publish_failure({HttpRangeError::ContentRangeMismatch,
                                         result.http_status, {}, 0, first.first, first.last,
                                         attempts_made, HttpTerminalReason::Permanent},
                                        no_client);
                    } else {
                        bool admitted = false;
                        {
                            std::lock_guard<std::mutex> lock(mutex_);
                            if (state_ == State::Opening) {
                                index_ = std::move(index);
                                index_->claim(0);
                                index_->transition(0, ChunkState::Downloading, ChunkState::Ready);
                                index_->transition(0, ChunkState::Ready, ChunkState::Committing);
                                total_ = total;
                                url_ = result.response.effective_url;
                                next_issue_ = 1;
                                stats_.consecutive_failures_current = 0;
                                ++stats_.completed;
                                stats_.committing_body_bytes = result.response.body.size();
                                stats_.committing_body_peak = result.response.body.size();
                                admitted = true;
                            }
                        }
                        if (admitted) {
                            const auto committed = ring_.commit(generation_, 0,
                                result.response.body.data(), result.response.body.size());
                            if (committed != ByteRingStatus::Ok) {
                                publish_failure({HttpRangeError::TransportError, 0, {}, 0, 0, 0}, no_client);
                            } else {
                                std::vector<std::uint8_t>().swap(result.response.body);
                                std::lock_guard<std::mutex> lock(mutex_);
                                if (state_ == State::Opening) {
                                    index_->transition(0, ChunkState::Committing, ChunkState::Committed);
                                    next_commit_ = 1;
                                    stats_.committed = 1;
                                    stats_.next_commit = 1;
                                    stats_.entry_limit = index_->entry_limit();
                                    stats_.entries_peak = index_->peak_entries();
                                    stats_.slots_in_use = 0;
                                    stats_.reserved_body_bytes = 0;
                                    stats_.committing_body_bytes = 0;
                                    success = true;
                                }
                            }
                        }
                    }
                }
            }
        }
    } catch (...) {
        publish_failure({HttpRangeError::TransportError, 0, {}, 0, 0, 0}, no_client);
    }

    if (success) {
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            if (state_ == State::Opening) {
                state_ = State::Active;
                if (next_commit_ < index_->count()) {
                    for (std::size_t i = 0; i < config_.download_workers; ++i) {
                        if (state_ != State::Active)
                            break;
                        workers_.emplace_back(launcher_([this, i] { worker(i); }));
                    }
                } else {
                    state_ = State::Finished;
                }
            } else {
                success = false;
            }
        } catch (...) {
            success = false;
            publish_failure({HttpRangeError::TransportError, 0, {}, 0, 0, 0}, no_client);
        }
    }
    bool finish_now = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        opening_ = false;
        success = success && (state_ == State::Active || state_ == State::Finished);
        opened_ = success;
        finish_now = success && state_ == State::Finished;
    }
    changed_.notify_all();
    if (finish_now)
        ring_.finish(generation_);
    if (!success)
        join_after_failure();
    return success;
}

void HttpChunkScheduler::update_peaks() noexcept {
    stats_.slots_peak = std::max(stats_.slots_peak, stats_.slots_in_use);
    stats_.reserved_body_peak = std::max(stats_.reserved_body_peak,
                                         stats_.reserved_body_bytes);
    stats_.active_gets_peak = std::max(stats_.active_gets_peak, stats_.active_gets);
    if (index_)
        stats_.entries_peak = std::max(stats_.entries_peak, index_->peak_entries());
}

HttpChunkScheduler::Slot* HttpChunkScheduler::slot_for(std::uint64_t number) noexcept {
    for (auto& slot : slots_)
        if (slot.used && slot.number == number)
            return &slot;
    return nullptr;
}

void HttpChunkScheduler::release_slot(Slot& slot) noexcept {
    std::vector<std::uint8_t>().swap(slot.body);
    slot.used = false;
    slot.ready = false;
    --stats_.slots_in_use;
    stats_.reserved_body_bytes -= config_.chunk_bytes;
}

void HttpChunkScheduler::clear_slots() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& slot : slots_)
        if (slot.used)
            release_slot(slot);
    stats_.slots_in_use = 0;
    stats_.reserved_body_bytes = 0;
    stats_.ready_body_bytes = 0;
    stats_.committing_body_bytes = 0;
    stats_.active_gets = 0;
}

void HttpChunkScheduler::worker(std::size_t client_index) noexcept {
    try {
        for (;;) {
            drain_ready();
            const auto permit = ring_.wait_for_production(generation_);
            if (permit != ByteRingStatus::Ok)
                return;
            ChunkRange range;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                const auto can_continue = [&] {
                    return state_ != State::Active || next_issue_ == index_->count() ||
                           stats_.slots_in_use < config_.download_workers;
                };
                if (!can_continue()) {
                    ++stats_.credit_waiters;
                    changed_.wait(lock, can_continue);
                    --stats_.credit_waiters;
                }
                if (state_ != State::Active || next_issue_ == index_->count())
                    return;
                // 许可不占容量，发放点重新核对水位。
                if (ring_.stats().production_paused)
                    continue;
                range = index_->range(next_issue_);
                if (!index_->claim(next_issue_))
                    throw std::runtime_error("chunk index claim failed");
                Slot* free_slot = nullptr;
                for (auto& slot : slots_)
                    if (!slot.used) { free_slot = &slot; break; }
                if (!free_slot)
                    throw std::runtime_error("chunk slot missing");
                free_slot->number = next_issue_++;
                free_slot->used = true;
                ++stats_.slots_in_use;
                stats_.reserved_body_bytes += config_.chunk_bytes;
                ++stats_.logical_claims;
                update_peaks();
            }
            HttpRangeRequest request;
            request.url = url_;
            request.first_byte = range.first;
            request.last_byte = range.last;
            request.max_body_bytes = config_.chunk_bytes;
            request.timeouts = config_.timeouts;
            for (std::size_t attempt = 1; ; ++attempt) {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (state_ != State::Active)
                        return;
                    ++stats_.active_gets;
                    ++stats_.issued;
                    if (attempt > 1)
                        ++stats_.retry_attempts;
                    update_peaks();
                }
                auto result = clients_[client_index]->get(request);
                AttemptDisposition disposition = AttemptDisposition::Aborted;
                HttpChunkFailure request_failure;
                bool accepted = false;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    --stats_.active_gets;
                    if (state_ != State::Active)
                        return;
                    if (result.error == HttpRangeError::None &&
                        (result.response.total_size != total_ ||
                         result.response.first_byte != range.first ||
                         result.response.last_byte != range.last ||
                         result.response.body.size() != range.length))
                        result.error = HttpRangeError::ContentRangeMismatch;
                    if (result.error != HttpRangeError::None) {
                        request_failure = make_failure(range, result);
                        request_failure.attempts = attempt;
                        disposition = on_attempt_failure_locked(request_failure);
                        if (disposition == AttemptDisposition::Terminal)
                            index_->transition(range.number, ChunkState::Downloading,
                                               ChunkState::Failed);
                    } else {
                        auto* slot = slot_for(range.number);
                        if (!slot || !index_->transition(range.number, ChunkState::Downloading,
                                                          ChunkState::Ready))
                            throw std::runtime_error("chunk ready transition failed");
                        slot->body = std::move(result.response.body);
                        slot->ready = true;
                        stats_.ready_body_bytes += slot->body.size();
                        stats_.ready_body_peak = std::max(stats_.ready_body_peak,
                                                           stats_.ready_body_bytes);
                        stats_.consecutive_failures_current = 0;
                        ++stats_.completed;
                        accepted = true;
                    }
                }
                changed_.notify_all();
                if (accepted)
                    break;
                if (disposition == AttemptDisposition::Terminal) {
                    signal_failure(request_failure, client_index);
                    return;
                }
                if (disposition != AttemptDisposition::Retry ||
                    !wait_backoff(State::Active, attempt))
                    return;
            }
        }
    } catch (...) {
        publish_failure({HttpRangeError::TransportError, 0, {}, 0, 0, 0}, client_index);
    }
}

void HttpChunkScheduler::drain_ready() noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != State::Active || commit_owner_)
            return;
        commit_owner_ = true;
    }
    for (;;) {
        std::uint64_t number = 0;
        ChunkRange range;
        std::vector<std::uint8_t> body;
        bool finish = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (state_ != State::Active) {
                commit_owner_ = false;
                return;
            }
            if (next_commit_ == index_->count()) {
                state_ = State::Finished;
                commit_owner_ = false;
                finish = true;
            } else {
                auto* slot = slot_for(next_commit_);
                if (!slot || !slot->ready) {
                    commit_owner_ = false;
                    return;
                }
                number = next_commit_;
                range = index_->range(number);
                index_->transition(number, ChunkState::Ready, ChunkState::Committing);
                body = std::move(slot->body);
                slot->ready = false;
                stats_.ready_body_bytes -= body.size();
                stats_.committing_body_bytes = body.size();
                stats_.committing_body_peak = std::max(stats_.committing_body_peak, body.size());
            }
        }
        if (finish) {
            ring_.finish(generation_);
            changed_.notify_all();
            return;
        }
        const auto result = ring_.commit(generation_, range.first, body.data(), body.size());
        std::vector<std::uint8_t>().swap(body);
        if (result != ByteRingStatus::Ok) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                stats_.committing_body_bytes = 0;
                index_->transition(number, ChunkState::Committing, ChunkState::Failed);
            }
            publish_failure({HttpRangeError::TransportError, 0, {}, number,
                             range.first, range.last}, no_client);
            std::lock_guard<std::mutex> lock(mutex_);
            commit_owner_ = false;
            return;
        }
        bool at_end = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stats_.committing_body_bytes = 0;
            index_->transition(number, ChunkState::Committing, ChunkState::Committed);
            auto* slot = slot_for(number);
            if (slot)
                release_slot(*slot);
            ++next_commit_;
            ++stats_.committed;
            stats_.next_commit = next_commit_;
            const auto snapshot = ring_.stats();
            index_->prune(snapshot.base, snapshot.end);
            update_peaks();
            at_end = next_commit_ == index_->count();
            if (at_end) {
                if (state_ == State::Active)
                    state_ = State::Finished;
                commit_owner_ = false;
            }
        }
        changed_.notify_all();
        if (at_end) {
            ring_.finish(generation_);
            return;
        }
    }
}

void HttpChunkScheduler::cancel_clients(std::size_t exclude_client) noexcept {
    std::array<HttpRangeClient*, 8> snapshot{};
    std::size_t count = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        count = clients_.size();
        for (std::size_t i = 0; i < count; ++i)
            snapshot[i] = clients_[i].get();
    }
    for (std::size_t i = 0; i < count; ++i)
        if (i != exclude_client)
            snapshot[i]->cancel();
}

void HttpChunkScheduler::publish_failure(HttpChunkFailure failure,
                                          std::size_t exclude_client) noexcept {
    bool first = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        first = record_failure_locked(failure);
    }
    if (!first)
        return;
    signal_failure(failure, exclude_client);
}

bool HttpChunkScheduler::record_failure_locked(HttpChunkFailure failure) noexcept {
    if (state_ == State::Cancelled || state_ == State::Failed || state_ == State::Finished)
        return false;
    if (failure.terminal_reason == HttpTerminalReason::None)
        failure.terminal_reason = HttpTerminalReason::Internal;
    // 包含 Client 成功后被源级大小/范围检查拒绝的尝试；请求前错误不计尝试。
    if (failure.terminal_reason == HttpTerminalReason::Permanent && failure.attempts != 0)
        ++stats_.permanent_failures;
    state_ = State::Failed;
    failure_ = failure;
    ++stats_.failed;
    return true;
}

void HttpChunkScheduler::signal_failure(HttpChunkFailure failure,
                                        std::size_t exclude_client) noexcept {
    changed_.notify_all();
    ring_.fail(generation_, failure_code(failure));
    cancel_clients(exclude_client);
}

void HttpChunkScheduler::join_workers() noexcept {
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait(lock, [this] { return !opening_; });
    if (cleanup_done_)
        return;
    if (cleanup_running_) {
        changed_.wait(lock, [this] { return cleanup_done_; });
        return;
    }
    cleanup_running_ = true;
    lock.unlock();
    for (auto& worker_thread : workers_)
        if (worker_thread.joinable())
            worker_thread.join();
    clear_slots();
    lock.lock();
    cleanup_done_ = true;
    cleanup_running_ = false;
    lock.unlock();
    changed_.notify_all();
}

void HttpChunkScheduler::cancel() noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = State::Cancelled;
    }
    changed_.notify_all();
    ring_.cancel();
    cancel_clients(no_client);
    join_workers();
}

void HttpChunkScheduler::join_after_failure() noexcept {
    bool failed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        failed = state_ == State::Failed;
    }
    if (failed)
        join_workers();
}

void HttpChunkScheduler::note_read() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (index_) {
            // 持有索引锁后取窗口，避免旧 end 删除刚提交的记录。
            const auto snapshot = ring_.stats();
            index_->prune(snapshot.base, snapshot.end);
        }
    }
    changed_.notify_all();
}

bool HttpChunkScheduler::cancelled() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_ == State::Cancelled;
}

bool HttpChunkScheduler::opened() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return opened_;
}

std::uint64_t HttpChunkScheduler::total_size() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return total_;
}

std::error_code HttpChunkScheduler::error_code() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return failure_code(failure_);
}

HttpChunkFailure HttpChunkScheduler::last_failure() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return failure_;
}

HttpChunkStats HttpChunkScheduler::stats() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

bool HttpChunkScheduler::fully_resident(std::uint64_t number) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto snapshot = ring_.stats();
    return index_ && index_->fully_resident(number, snapshot.generation,
                                             snapshot.base, snapshot.end);
}
