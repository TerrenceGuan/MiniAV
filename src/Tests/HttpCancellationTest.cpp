#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "Media/Http/HttpRangeClient.h"
#include "Media/Http/WinHttpRangeBackend.h"
#include "Tests/Support/LoopbackHttpServer.h"
#include "Tests/Support/TestRunner.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <future>
#include <iomanip>
#include <iostream>
#include <iphlpapi.h>
#include <mutex>
#include <psapi.h>
#include <set>
#include <stdexcept>
#include <thread>
#include <tlhelp32.h>
#include <vector>
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using miniav::test::LoopbackHttpReply;
using miniav::test::LoopbackHttpServer;

// 测试信号门。
class Gate {
  public:
    void signal() {
        std::lock_guard<std::mutex> lock(mutex_);
        ready_ = true;
        changed_.notify_all();
    }
    void wait() {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!changed_.wait_for(lock, 10s, [this] { return ready_; }))
            throw std::runtime_error("test gate timed out");
    }

  private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool ready_ = false;
};

HttpRangeRequest request(std::uint16_t port) {
    HttpRangeRequest result;
    result.url = "http://127.0.0.1:" + std::to_string(port) + "/media";
    result.last_byte = 3;
    result.timeouts.connect = 5s;
    result.timeouts.read = 5s;
    return result;
}

HttpBackendOpenResult range_head() {
    return {HttpBackendError::None,
            {},
            206,
            {{"Content-Range", "bytes 0-3/4"}, {"Content-Length", "4"}}};
}

// 可控的执行器及回收检查。
struct ScriptState {
    std::function<HttpBackendOpenResult()> open_action;
    std::function<void()> destroy_action;
    Gate cancel_entered;
    Gate cancel_release;
    bool hold_cancel = false;
    std::atomic<int> opened{0};
    std::atomic<int> destroyed{0};
    std::atomic<int> cancelled{0};
};

class ScriptBackend final : public IHttpRangeBackend {
  public:
    explicit ScriptBackend(std::shared_ptr<ScriptState> state) : state_(std::move(state)) {}
    ~ScriptBackend() override {
        if (state_->destroy_action)
            state_->destroy_action();
        ++state_->destroyed;
    }
    HttpBackendOpenResult open(const HttpUrl&, std::uint64_t, std::uint64_t,
                               const HttpTimeouts&) override {
        ++state_->opened;
        return state_->open_action ? state_->open_action() : range_head();
    }
    HttpBackendReadResult read_some(std::uint8_t* data, std::size_t capacity) override {
        if (capacity < 4)
            return {};
        std::memcpy(data, "done", 4);
        return {HttpBackendError::None, {}, 4, false};
    }
    void cancel() noexcept override {
        ++state_->cancelled;
        state_->cancel_entered.signal();
        if (state_->hold_cancel)
            state_->cancel_release.wait();
    }

  private:
    std::shared_ptr<ScriptState> state_;
};

// 仅观测公开终态，不用轮询实现取消。
bool await_terminal(HttpRangeClient& client) {
    const auto deadline = Clock::now() + 2s;
    while (Clock::now() < deadline) {
        if (client.get(request(1)).error == HttpRangeError::Cancelled)
            return true;
        std::this_thread::yield();
    }
    return false;
}

bool cancel_factory_and_redirect_gap() {
    for (const int blocked_factory : {1, 2}) {
        Gate entered;
        Gate release;
        auto first = std::make_shared<ScriptState>();
        auto second = std::make_shared<ScriptState>();
        first->open_action = [] {
            return HttpBackendOpenResult{HttpBackendError::None, {}, 302, {{"Location", "/next"}}};
        };
        int factories = 0;
        HttpRangeClient client([&]() -> std::unique_ptr<IHttpRangeBackend> {
            const int current = ++factories;
            if (current == blocked_factory) {
                entered.signal();
                release.wait();
            }
            return std::make_unique<ScriptBackend>(current == 1 ? first : second);
        });
        auto work = std::async(std::launch::async, [&] { return client.get(request(1)); });
        entered.wait();
        auto cancelling = std::async(std::launch::async, [&] { client.cancel(); });
        const bool terminal = await_terminal(client);
        const bool waited = cancelling.wait_for(0ms) != std::future_status::ready;
        release.signal();
        cancelling.get();
        const auto result = work.get();
        if (!terminal || !waited || result.error != HttpRangeError::Cancelled ||
            !result.response.body.empty() || factories != blocked_factory ||
            (blocked_factory == 1 ? first->opened.load() : second->opened.load()) != 0 ||
            first->destroyed != 1 || (blocked_factory == 2 && second->destroyed != 1))
            return false;
    }
    return true;
}

bool cancel_before_result_publication() {
    for (const bool timeout : {false, true}) {
        Gate destroying;
        Gate release;
        auto state = std::make_shared<ScriptState>();
        if (timeout) {
            state->open_action = [] {
                return HttpBackendOpenResult{HttpBackendError::ReadTimeout, {}, 0, {}};
            };
        }
        state->destroy_action = [&] {
            destroying.signal();
            release.wait();
        };
        HttpRangeClient client([state] { return std::make_unique<ScriptBackend>(state); });
        auto work = std::async(std::launch::async, [&] { return client.get(request(1)); });
        destroying.wait();
        auto cancelling = std::async(std::launch::async, [&] { client.cancel(); });
        const bool terminal = await_terminal(client);
        const bool waited = cancelling.wait_for(0ms) != std::future_status::ready;
        release.signal();
        cancelling.get();
        const auto result = work.get();
        if (!terminal || !waited || result.error != HttpRangeError::Cancelled ||
            !result.response.body.empty() || state->destroyed != 1)
            return false;
    }
    return true;
}

bool concurrent_cancel_waits_for_cleanup() {
    Gate opened;
    auto state = std::make_shared<ScriptState>();
    state->hold_cancel = true;
    state->open_action = [&] {
        opened.signal();
        state->cancel_entered.wait();
        return HttpBackendOpenResult{HttpBackendError::Cancelled, {}, 0, {}};
    };
    HttpRangeClient client([state] { return std::make_unique<ScriptBackend>(state); });
    auto work = std::async(std::launch::async, [&] { return client.get(request(1)); });
    opened.wait();
    auto first = std::async(std::launch::async, [&] { client.cancel(); });
    state->cancel_entered.wait();
    auto second = std::async(std::launch::async, [&] { client.cancel(); });
    const bool waited = first.wait_for(0ms) != std::future_status::ready &&
                        second.wait_for(0ms) != std::future_status::ready;
    state->cancel_release.signal();
    first.get();
    second.get();
    return waited && work.get().error == HttpRangeError::Cancelled && state->cancelled == 1 &&
           state->destroyed == 1;
}

bool cancellation_during_factory_exception() {
    Gate entered;
    Gate release;
    HttpRangeClient client([&]() -> std::unique_ptr<IHttpRangeBackend> {
        entered.signal();
        release.wait();
        throw std::runtime_error("injected factory failure");
    });
    auto work = std::async(std::launch::async, [&] { return client.get(request(1)); });
    entered.wait();
    auto cancelling = std::async(std::launch::async, [&] { client.cancel(); });
    const bool terminal = await_terminal(client);
    release.signal();
    cancelling.get();
    try {
        if (!terminal || work.get().error != HttpRangeError::Cancelled)
            return false;
    } catch (...) {
        return false;
    }
    int calls = 0;
    HttpRangeClient retry([&]() -> std::unique_ptr<IHttpRangeBackend> {
        if (++calls == 1)
            throw std::runtime_error("injected uncancelled failure");
        return std::make_unique<ScriptBackend>(std::make_shared<ScriptState>());
    });
    return retry.get(request(1)).error == HttpRangeError::TransportError &&
           retry.get(request(1)).error == HttpRangeError::None;
}

// 记录首批正文已实际读回。
class ObservedBackend final : public IHttpRangeBackend {
  public:
    explicit ObservedBackend(Gate& first_read)
        : backend_(make_winhttp_range_backend()), first_read_(first_read) {}
    HttpBackendOpenResult open(const HttpUrl& url, std::uint64_t first, std::uint64_t last,
                               const HttpTimeouts& timeouts) override {
        return backend_->open(url, first, last, timeouts);
    }
    HttpBackendReadResult read_some(std::uint8_t* data, std::size_t capacity) override {
        const auto result = backend_->read_some(data, capacity);
        if (result.bytes_read > 0)
            first_read_.signal();
        return result;
    }
    void cancel() noexcept override {
        backend_->cancel();
    }

  private:
    std::unique_ptr<IHttpRangeBackend> backend_;
    Gate& first_read_;
};

struct ProcessSample {
    DWORD handles = 0;
    DWORD threads = 0;
    SIZE_T private_bytes = 0;
};

ProcessSample sample_process() {
    ProcessSample result;
    if (!GetProcessHandleCount(GetCurrentProcess(), &result.handles))
        throw std::runtime_error("GetProcessHandleCount failed");
    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    if (!GetProcessMemoryInfo(GetCurrentProcess(),
                              reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory)))
        throw std::runtime_error("GetProcessMemoryInfo failed");
    result.private_bytes = memory.PrivateUsage;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        throw std::runtime_error("thread snapshot failed");
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    if (Thread32First(snapshot, &entry)) {
        do {
            if (entry.th32OwnerProcessID == GetCurrentProcessId())
                ++result.threads;
        } while (Thread32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return result;
}

void print_sample(const char* label, int cycles, const ProcessSample& sample) {
    std::cout << "[ RESOURCE ] " << label << " cycles=" << cycles << " handles=" << sample.handles
              << " threads=" << sample.threads << " private_bytes=" << sample.private_bytes << '\n';
}

struct Latency {
    std::vector<double> cancel_ms;
    std::vector<double> get_ms;
    void record(Clock::time_point start, Clock::time_point cancelled, Clock::time_point returned) {
        cancel_ms.push_back(std::chrono::duration<double, std::milli>(cancelled - start).count());
        get_ms.push_back(std::chrono::duration<double, std::milli>(returned - start).count());
    }
    void print(const char* label) const {
        auto print_one = [&](const char* metric, std::vector<double> values) {
            std::sort(values.begin(), values.end());
            const auto count = values.size();
            std::cout << "[ LATENCY  ] " << label << ' ' << metric << " n=" << count
                      << " p50_ms=" << values[(count - 1) / 2]
                      << " p95_ms=" << values[(count * 95 + 99) / 100 - 1]
                      << " max_ms=" << values.back() << '\n';
        };
        print_one("cancel", cancel_ms);
        print_one("get", get_ms);
    }
};

const std::string response_head = "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 0-3/4\r\n"
                                  "Content-Length: 4\r\nConnection: close\r\n\r\n";

struct CaseControl {
    Gate entered;
    Gate release;
    Gate first_read;
    Gate finished;
};

// 重复打开同一媒体服务，避免把不同源站的系统缓存当成请求泄漏。
class ResourceServer {
  public:
    ResourceServer()
        : server_(
              [this](const std::string& raw, std::size_t) {
                  std::shared_ptr<CaseControl> control;
                  {
                      std::lock_guard<std::mutex> lock(mutex_);
                      control = current_;
                  }
                  const int mode = raw.at(9) - '0';
                  LoopbackHttpReply reply;
                  if (mode == 1)
                      reply.chunks = {{"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: "
                                       "close\r\n\r\n",
                                       0ms}};
                  else if (mode == 2)
                      reply.chunks = {{response_head + "ab", 0ms}};
                  else if (mode == 3 && raw.find("/final") == std::string::npos)
                      return LoopbackHttpReply{{{"HTTP/1.1 302 Found\r\nLocation: /mode3/final\r\n"
                                                 "Content-Length: 0\r\nConnection: close\r\n\r\n",
                                                 0ms}}};
                  else if (mode == 6)
                      reply.chunks = {{response_head + "d", 0ms},
                                      {"one", 0ms, [control] { control->release.wait(); }}};
                  else {
                      if (mode == 4 || mode == 5) {
                          control->entered.signal();
                          control->release.wait();
                      }
                      reply.chunks = {{response_head + "done", 0ms}};
                  }
                  reply.after_send = [control] { control->finished.signal(); };
                  return reply;
              },
              2720) {}
    std::uint16_t port() const {
        return server_.port();
    }
    bool valid() const {
        return server_.valid();
    }
    void select(std::shared_ptr<CaseControl> control) {
        std::lock_guard<std::mutex> lock(mutex_);
        current_ = std::move(control);
    }

  private:
    std::mutex mutex_;
    std::shared_ptr<CaseControl> current_;
    LoopbackHttpServer server_;
};

// 成功、状态错误、短包、跳转、超时及两种取消交替运行。
bool run_network_case(ResourceServer& server, int mode, Latency& header_latency,
                      Latency& body_latency, ProcessSample& peak) {
    auto control = std::make_shared<CaseControl>();
    server.select(control);
    if (!server.valid())
        return false;
    HttpRangeClient client([&] { return std::make_unique<ObservedBackend>(control->first_read); });
    auto value = request(server.port());
    value.url =
        "http://127.0.0.1:" + std::to_string(server.port()) + "/mode" + std::to_string(mode);
    if (mode == 4)
        value.timeouts.read = 20ms;
    HttpRangeResult result;
    if (mode == 5 || mode == 6) {
        auto work = std::async(std::launch::async, [&] { return client.get(value); });
        (mode == 5 ? control->entered : control->first_read).wait();
        const auto active = sample_process();
        peak.handles = std::max(peak.handles, active.handles);
        peak.threads = std::max(peak.threads, active.threads);
        peak.private_bytes = std::max(peak.private_bytes, active.private_bytes);
        const auto start = Clock::now();
        client.cancel();
        const auto cancelled = Clock::now();
        result = work.get();
        const auto returned = Clock::now();
        (mode == 5 ? header_latency : body_latency).record(start, cancelled, returned);
        control->release.signal();
    } else {
        result = client.get(value);
        control->release.signal();
    }
    control->finished.wait();
    client.cancel();
    const HttpRangeError expected[] = {HttpRangeError::None,        HttpRangeError::NotFound,
                                       HttpRangeError::ShortBody,   HttpRangeError::None,
                                       HttpRangeError::ReadTimeout, HttpRangeError::Cancelled,
                                       HttpRangeError::Cancelled};
    if (result.error != expected[mode]) {
        std::cerr << "mode " << mode << " got " << http_range_error_name(result.error) << '\n';
        return false;
    }
    return result.error == HttpRangeError::None ? result.response.body.size() == 4
                                                : result.response.body.empty();
}

bool resource_stability() {
    ResourceServer server;
    Latency header_latency;
    Latency body_latency;
    ProcessSample peak;
    for (int cycle = 0; cycle < 20; ++cycle)
        for (int mode = 0; mode < 7; ++mode)
            if (!run_network_case(server, mode, header_latency, body_latency, peak))
                return false;
    const auto baseline = sample_process();
    print_sample("warm", 0, baseline);
    bool stable = true;
    for (int round = 1; round <= 2; ++round) {
        for (int batch = 1; batch <= 8; ++batch) {
            for (int cycle = 0; cycle < 20; ++cycle)
                for (int mode = 0; mode < 7; ++mode)
                    if (!run_network_case(server, mode, header_latency, body_latency, peak))
                        return false;
            print_sample(("round" + std::to_string(round)).c_str(), batch * 20, sample_process());
        }
        // 这是系统空闲回收观测，不用于实现或触发取消。
        for (int seconds = 10; seconds <= 70; seconds += 10) {
            Sleep(10000);
            print_sample(("idle" + std::to_string(round)).c_str(), seconds, sample_process());
        }
        const auto settled = sample_process();
        stable =
            stable && settled.handles <= baseline.handles && settled.threads <= baseline.threads;
    }
    print_sample("sampled_peak", 320, peak);
    header_latency.print("headers");
    body_latency.print("partial_body");
    return stable;
}

// 查询当前进程的连接状态。
std::vector<MIB_TCPROW_OWNER_PID> tcp_rows(std::uint16_t remote_port) {
    DWORD size = 0;
    GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0);
    size += 64 * sizeof(MIB_TCPROW_OWNER_PID);
    std::vector<unsigned char> storage(size);
    if (GetExtendedTcpTable(storage.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0) !=
        NO_ERROR)
        throw std::runtime_error("GetExtendedTcpTable failed");
    const auto* table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(storage.data());
    std::vector<MIB_TCPROW_OWNER_PID> result;
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const auto& row = table->table[i];
        if (row.dwOwningPid == GetCurrentProcessId() &&
            ntohs(static_cast<u_short>(row.dwRemotePort)) == remote_port)
            result.push_back(row);
    }
    return result;
}

// 填满本机监听队列，不接受连接。
class FullListener {
  public:
    FullListener() {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
            throw std::runtime_error("WSAStartup failed");
        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (listener_ == INVALID_SOCKET ||
            bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
            listen(listener_, 1) != 0)
            throw std::runtime_error("listener setup failed");
        int size = sizeof(address);
        getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size);
        port_ = ntohs(address.sin_port);
        for (int i = 0; i < 32; ++i) {
            const SOCKET filler = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            fillers_.push_back(filler);
            u_long nonblocking = 1;
            ioctlsocket(filler, FIONBIO, &nonblocking);
            connect(filler, reinterpret_cast<sockaddr*>(&address), sizeof(address));
            sockaddr_in local{};
            int local_size = sizeof(local);
            getsockname(filler, reinterpret_cast<sockaddr*>(&local), &local_size);
            filler_ports_.insert(ntohs(local.sin_port));
            fd_set writable;
            FD_ZERO(&writable);
            FD_SET(filler, &writable);
            timeval timeout{0, 5000};
            select(0, nullptr, &writable, nullptr, &timeout);
        }
    }
    ~FullListener() {
        for (SOCKET filler : fillers_)
            closesocket(filler);
        if (listener_ != INVALID_SOCKET)
            closesocket(listener_);
        WSACleanup();
    }
    std::uint16_t port() const {
        return port_;
    }
    bool is_filler(DWORD port) const {
        return filler_ports_.count(ntohs(static_cast<u_short>(port))) != 0;
    }

  private:
    SOCKET listener_ = INVALID_SOCKET;
    std::vector<SOCKET> fillers_;
    std::set<std::uint16_t> filler_ports_;
    std::uint16_t port_ = 0;
};

bool real_connect_cancel() {
    FullListener server;
    Latency latency;
    for (int iteration = 0; iteration < 20; ++iteration) {
        HttpRangeClient client;
        auto value = request(server.port());
        value.timeouts.connect = 500ms;
        auto work = std::async(std::launch::async, [&] { return client.get(value); });
        DWORD pending_port = 0;
        const auto deadline = Clock::now() + 2s;
        while (Clock::now() < deadline && work.wait_for(0ms) != std::future_status::ready) {
            for (const auto& row : tcp_rows(server.port())) {
                if (!server.is_filler(row.dwLocalPort) && row.dwState == MIB_TCP_STATE_SYN_SENT)
                    pending_port = row.dwLocalPort;
            }
            if (pending_port != 0)
                break;
            std::this_thread::yield();
        }
        const auto start = Clock::now();
        client.cancel();
        const auto cancelled = Clock::now();
        const auto result = work.get();
        latency.record(start, cancelled, Clock::now());
        bool remains = false;
        for (const auto& row : tcp_rows(server.port()))
            remains = remains || row.dwLocalPort == pending_port;
        if (pending_port == 0 || result.error != HttpRangeError::Cancelled ||
            !result.response.body.empty() || remains) {
            std::cerr << "connect iteration=" << iteration << " pending=" << (pending_port != 0)
                      << " error=" << http_range_error_name(result.error) << " remains=" << remains
                      << '\n';
            return false;
        }
    }
    std::cout << "[ MEASURE  ] connect SYN_SENT verified=20 removed=20\n";
    latency.print("connect");
    HttpRangeClient timed;
    auto value = request(server.port());
    value.timeouts.connect = 100ms;
    const auto start = Clock::now();
    const auto result = timed.get(value);
    std::cout << "[ MEASURE  ] connect timeout_ms="
              << std::chrono::duration<double, std::milli>(Clock::now() - start).count() << '\n';
    timed.cancel();
    return result.error == HttpRangeError::ConnectTimeout && result.response.body.empty();
}

} // 匿名命名空间

int main(int argc, char** argv) {
    std::cout << std::unitbuf << std::fixed << std::setprecision(3);
    if (argc > 1 && std::string(argv[1]) == "--connect")
        return real_connect_cancel() ? 0 : 1;
    if (argc > 1 && std::string(argv[1]) == "--resources")
        return resource_stability() ? 0 : 1;
    const miniav::test::TestCase tests[] = {
        {"cancel during factory and redirect gap", cancel_factory_and_redirect_gap},
        {"cancel before success or timeout publication", cancel_before_result_publication},
        {"concurrent cancel waits for cleanup", concurrent_cancel_waits_for_cleanup},
        {"cancel during factory exception", cancellation_during_factory_exception},
        {"real TCP connect cancellation", real_connect_cancel},
        {"repeated requests and process resources", resource_stability},
    };
    return miniav::test::run_test_cases("http_cancellation", tests);
}
