#pragma once

#include "Media/DataSource/ByteRingBuffer.h"
#include "Media/DataSource/ChunkIndex.h"
#include "Media/Http/HttpRangeClient.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

enum class HttpFailureClass { Success, Retryable, Permanent, Cancelled };
HttpFailureClass classify_http_failure(HttpRangeError error, int http_status,
                                       const std::error_code& system_error) noexcept;

enum class HttpTerminalReason { None, Permanent, RetryExhausted, ConsecutiveLimit, Internal };

struct HttpRetryPolicy {
    std::size_t max_retries = 2;
    std::chrono::milliseconds initial_backoff{100};
    std::chrono::milliseconds max_backoff{1000};
    std::size_t consecutive_failure_limit = 4;
};

// 下载参数。
struct HttpDataSourceConfig {
    ByteRingBufferConfig ring;
    std::size_t chunk_bytes = 512U * 1024U;
    std::size_t download_workers = 2;
    std::size_t max_index_entries = 4096;
    HttpTimeouts timeouts;
    HttpRetryPolicy retry;

    // 分配缓冲和任务槽之前校验。
    void validate() const;
};

// 首个触发终态的原始错误；临时失败仅计入聚合统计。
struct HttpChunkFailure {
    HttpRangeError error = HttpRangeError::None;
    int http_status = 0;
    std::error_code system_error;
    std::uint64_t number = 0;
    std::uint64_t first = 0;
    std::uint64_t last = 0;
    std::size_t attempts = 0;
    HttpTerminalReason terminal_reason = HttpTerminalReason::None;
};

// 调度和预算快照。
struct HttpChunkStats {
    std::size_t entry_limit = 0;
    std::size_t entries_peak = 0;
    std::size_t slots_in_use = 0;
    std::size_t slots_peak = 0;
    std::size_t credit_waiters = 0;
    std::size_t reserved_body_bytes = 0;
    std::size_t reserved_body_peak = 0;
    std::size_t ready_body_bytes = 0;
    std::size_t ready_body_peak = 0;
    std::size_t committing_body_bytes = 0;
    std::size_t committing_body_peak = 0;
    std::size_t active_gets = 0;
    std::size_t active_gets_peak = 0;
    std::uint64_t issued = 0;
    std::uint64_t completed = 0;
    std::uint64_t committed = 0;
    std::uint64_t failed = 0;
    std::uint64_t next_commit = 0;
    std::uint64_t logical_claims = 0;
    std::uint64_t retry_attempts = 0;
    std::uint64_t retryable_failures = 0;
    std::uint64_t permanent_failures = 0;
    std::size_t consecutive_failures_current = 0;
    std::size_t consecutive_failures_peak = 0;
    std::size_t retry_waiters = 0;
    std::uint64_t seeks = 0;
    std::uint64_t cache_hit_seeks = 0;
    std::uint64_t reused_chunks = 0;
    std::uint64_t avoided_requests = 0;
    std::uint64_t avoided_download_bytes = 0;
};

enum class HttpSeekStatus { Success, Cancelled, Error };
struct HttpSeekResult {
    HttpSeekStatus status = HttpSeekStatus::Error;
    std::error_code error;
    std::uint64_t generation = 0;
    bool cache_hit = false;
};

// 独立下载调度器；由外部持有的缓冲区提供读取通道。
class HttpChunkScheduler {
  public:
    using WorkerLauncher = std::function<std::thread(std::function<void()>)>;
    HttpChunkScheduler(ByteRingBuffer& ring, HttpDataSourceConfig config,
                       HttpBackendFactory backend_factory = {}, WorkerLauncher launcher = {});
    ~HttpChunkScheduler();
    HttpChunkScheduler(const HttpChunkScheduler&) = delete;
    HttpChunkScheduler& operator=(const HttpChunkScheduler&) = delete;

    // 首片发现大小并提交，随后启动下载线程。
    bool open(const std::string& url);
    // 由普通调用线程执行；切换时回收旧轮次后才启动新轮次。
    HttpSeekResult seek_to(std::uint64_t target);
    // 非 worker 调用；终态取消并等待全部线程退出。
    void cancel() noexcept;
    // 读取后通知元数据窗口变化。
    void note_read();
    void note_consumed(std::uint64_t first, std::size_t size);
    // 请求失败后收敛线程；不改变失败语义。
    void join_after_failure() noexcept;
    bool cancelled() const noexcept;
    bool opened() const noexcept;
    std::uint64_t total_size() const noexcept;
    std::error_code error_code() const noexcept;
    HttpChunkFailure last_failure() const noexcept;
    HttpChunkStats stats() const noexcept;
    bool fully_resident(std::uint64_t number) const;

  private:
    enum class State { New, Opening, Active, Seeking, Finished, Failed, Cancelled };
    enum class AttemptDisposition { Retry, Terminal, Aborted };
    struct Slot {
        std::uint64_t number = 0;
        std::vector<std::uint8_t> body;
        bool used = false;
        bool ready = false;
    };

    void worker(std::size_t client_index, std::uint64_t epoch, std::uint64_t generation,
                std::shared_ptr<HttpRangeClient> client) noexcept;
    void drain_ready(std::uint64_t epoch, std::uint64_t generation) noexcept;
    void publish_failure(HttpChunkFailure failure, std::size_t exclude_client,
                         std::uint64_t epoch = 0, std::uint64_t generation = 0) noexcept;
    bool record_failure_locked(HttpChunkFailure failure) noexcept;
    AttemptDisposition on_attempt_failure_locked(HttpChunkFailure& failure) noexcept;
    bool wait_backoff(State expected, std::size_t failed_attempt, std::uint64_t epoch);
    std::chrono::milliseconds retry_delay(std::size_t failed_attempt) const noexcept;
    void signal_failure(HttpChunkFailure failure, std::size_t exclude_client,
                        std::uint64_t generation) noexcept;
    void cancel_clients(std::size_t exclude_client) noexcept;
    void join_workers() noexcept;
    Slot* slot_for(std::uint64_t number) noexcept;
    void release_slot(Slot& slot) noexcept;
    void clear_slots() noexcept;
    void update_peaks() noexcept;

    ByteRingBuffer& ring_;
    const HttpDataSourceConfig config_;
    const HttpBackendFactory backend_factory_;
    const WorkerLauncher launcher_;
    mutable std::mutex lifecycle_mutex_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    State state_ = State::New;
    bool opening_ = false;
    bool opened_ = false;
    bool cleanup_running_ = false;
    bool cleanup_done_ = false;
    bool commit_owner_ = false;
    std::string url_;
    std::uint64_t total_ = 0;
    std::uint64_t generation_ = 1;
    std::uint64_t epoch_ = 1;
    std::uint64_t next_issue_ = 0;
    std::uint64_t next_commit_ = 0;
    std::unique_ptr<ChunkIndex> index_;
    std::vector<Slot> slots_;
    std::vector<std::shared_ptr<HttpRangeClient>> clients_;
    std::vector<std::thread> workers_;
    std::uint64_t cached_begin_ = 0;
    std::uint64_t cached_end_ = 0;
    std::uint64_t next_cached_count_ = 0;
    HttpChunkFailure failure_;
    HttpChunkStats stats_;
};
