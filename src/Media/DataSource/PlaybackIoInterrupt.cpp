#include "Media/DataSource/PlaybackIoInterrupt.h"

#include <utility>

PlaybackIoInterrupt::PlaybackIoInterrupt(std::chrono::milliseconds operation_timeout)
    : operation_timeout_(operation_timeout),
      control_thread_(&PlaybackIoInterrupt::control_loop, this) {}

PlaybackIoInterrupt::~PlaybackIoInterrupt() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        closing_ = true;
        ++revision_;
    }
    changed_.notify_all();
    if (control_thread_.joinable())
        control_thread_.join();
}

void PlaybackIoInterrupt::bind_source(std::shared_ptr<IDataSource> source) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        source_ = std::move(source);
        cancellation_started_ = false;
        ++revision_;
    }
    changed_.notify_all();
}

void PlaybackIoInterrupt::unbind_source(const std::shared_ptr<IDataSource>& source) noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (source_ == source) {
            source_.reset();
            ++revision_;
        }
    }
    changed_.notify_all();
}

void PlaybackIoInterrupt::begin_operation() noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!interrupted_.load(std::memory_order_acquire) &&
            operation_timeout_.count() > 0)
            deadline_ = std::chrono::steady_clock::now() + operation_timeout_;
        ++revision_;
    }
    changed_.notify_all();
}

void PlaybackIoInterrupt::end_operation() noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        deadline_.reset();
        ++revision_;
    }
    changed_.notify_all();
}

void PlaybackIoInterrupt::request_stop() noexcept {
    interrupted_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        deadline_.reset();
        ++revision_;
    }
    changed_.notify_all();
}

bool PlaybackIoInterrupt::interrupted() const noexcept {
    return interrupted_.load(std::memory_order_acquire);
}

bool PlaybackIoInterrupt::timed_out() const noexcept {
    return timed_out_.load(std::memory_order_acquire);
}

void PlaybackIoInterrupt::control_loop() noexcept {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        if (closing_)
            return;
        if (interrupted_.load(std::memory_order_acquire) && source_ &&
            !cancellation_started_) {
            cancellation_started_ = true;
            auto source = source_;
            lock.unlock();
            source->cancel();
            lock.lock();
            continue;
        }
        const auto revision = revision_;
        if (deadline_ && !interrupted_.load(std::memory_order_acquire)) {
            if (!changed_.wait_until(lock, *deadline_, [&] {
                    return closing_ || revision_ != revision;
                })) {
                timed_out_.store(true, std::memory_order_release);
                interrupted_.store(true, std::memory_order_release);
                deadline_.reset();
                ++revision_;
            }
        } else {
            changed_.wait(lock, [&] { return closing_ || revision_ != revision; });
        }
    }
}
