#pragma once

#include "Media/DataSource/IDataSource.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

// A session-scoped control path. Its thread only observes a deadline and
// performs terminal source cancellation; it never reads or decodes media.
class PlaybackIoInterrupt final {
public:
    explicit PlaybackIoInterrupt(
        std::chrono::milliseconds operation_timeout = std::chrono::seconds(30));
    ~PlaybackIoInterrupt();

    PlaybackIoInterrupt(const PlaybackIoInterrupt&) = delete;
    PlaybackIoInterrupt& operator=(const PlaybackIoInterrupt&) = delete;

    void bind_source(std::shared_ptr<IDataSource> source);
    void unbind_source(const std::shared_ptr<IDataSource>& source) noexcept;
    void begin_operation() noexcept;
    void end_operation() noexcept;
    void request_stop() noexcept;
    bool interrupted() const noexcept;
    bool timed_out() const noexcept;

private:
    void control_loop() noexcept;

    const std::chrono::milliseconds operation_timeout_;
    std::atomic<bool> interrupted_{false};
    std::atomic<bool> timed_out_{false};
    std::mutex mutex_;
    std::condition_variable changed_;
    std::shared_ptr<IDataSource> source_;
    std::optional<std::chrono::steady_clock::time_point> deadline_;
    std::uint64_t revision_ = 0;
    bool cancellation_started_ = false;
    bool closing_ = false;
    std::thread control_thread_;
};
