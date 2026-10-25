#include "Media/Http/WinHttpRangeBackend.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include <windows.h>
#include <winhttp.h>

namespace {

// 转换为宽字符文本。
std::wstring utf8_to_wide(const std::string& text) {
    if (text.empty() || text.size() > static_cast<std::size_t>(INT_MAX))
        return {};
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                           static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0)
        return {};
    std::wstring result(static_cast<std::size_t>(needed), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                            static_cast<int>(text.size()), result.data(), needed) != needed) {
        return {};
    }
    return result;
}

// 转换为字节文本。
std::string wide_to_utf8(const std::wstring& text) {
    if (text.empty() || text.size() > static_cast<std::size_t>(INT_MAX))
        return {};
    const int needed =
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
                            static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
        return {};
    std::string result(static_cast<std::size_t>(needed), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
                            static_cast<int>(text.size()), result.data(), needed, nullptr,
                            nullptr) != needed) {
        return {};
    }
    return result;
}

// 映射系统错误。
HttpBackendError map_error(DWORD error, HttpBackendError timeout_kind) {
    if (error == ERROR_WINHTTP_TIMEOUT || error == WAIT_TIMEOUT)
        return timeout_kind;
    if (error == ERROR_WINHTTP_INVALID_SERVER_RESPONSE) {
        return HttpBackendError::MalformedResponse;
    }
    if (error == ERROR_WINHTTP_HEADER_SIZE_OVERFLOW) {
        return HttpBackendError::HeaderTooLarge;
    }
    return HttpBackendError::TransportError;
}

// 异步回调的共享状态。
struct CallbackState {
    HANDLE completed = CreateEventW(nullptr, TRUE, FALSE, nullptr); // 操作完成事件。
    HANDLE closed = CreateEventW(nullptr, TRUE, FALSE, nullptr); // 句柄关闭事件。
    std::mutex mutex; // 回调数据锁。
    DWORD status = 0; // 回调状态。
    DWORD error = 0; // 系统错误码。
    DWORD bytes = 0; // 本次字节数。
    bool request_sent = false; // 请求已发出。
    std::chrono::steady_clock::time_point sent_at; // 发出时间。
    std::chrono::steady_clock::time_point started_at; // 等待起点。
    std::chrono::steady_clock::time_point completed_at; // 回调时间。

    ~CallbackState() {
        if (completed)
            CloseHandle(completed);
        if (closed)
            CloseHandle(closed);
    }
};

// 接收请求状态回调。
void CALLBACK status_callback(HINTERNET, DWORD_PTR context, DWORD status, void* information,
                              DWORD information_length) {
    auto* state = reinterpret_cast<CallbackState*>(context);
    if (!state)
        return;
    if (status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
        SetEvent(state->closed);
        return;
    }
    if (status != WINHTTP_CALLBACK_STATUS_REQUEST_SENT &&
        status != WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE &&
        status != WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE &&
        status != WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE &&
        status != WINHTTP_CALLBACK_STATUS_READ_COMPLETE &&
        status != WINHTTP_CALLBACK_STATUS_REQUEST_ERROR)
        return;

    std::lock_guard<std::mutex> lock(state->mutex);
    if (status == WINHTTP_CALLBACK_STATUS_REQUEST_SENT) {
        state->request_sent = true;
        state->sent_at = std::chrono::steady_clock::now();
        SetEvent(state->completed);
        return;
    }
    state->status = status;
    state->completed_at = std::chrono::steady_clock::now();
    state->bytes = status == WINHTTP_CALLBACK_STATUS_READ_COMPLETE
                       ? information_length
                       : (status == WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE && information &&
                                  information_length >= sizeof(DWORD)
                              ? *static_cast<DWORD*>(information)
                              : 0);
    state->error = status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR && information &&
                           information_length >= sizeof(WINHTTP_ASYNC_RESULT)
                       ? static_cast<WINHTTP_ASYNC_RESULT*>(information)->dwError
                       : 0;
    SetEvent(state->completed);
}

// 系统分片请求执行器。
class WinHttpRangeBackend final : public IHttpRangeBackend {
  public:
    ~WinHttpRangeBackend() override {
        close_request();
        if (connection_)
            WinHttpCloseHandle(connection_);
        if (session_)
            WinHttpCloseHandle(session_);
        if (cancel_event_)
            CloseHandle(cancel_event_);
    }

    // 建立请求并读取响应头。
    HttpBackendOpenResult open(const HttpUrl& url, std::uint64_t first, std::uint64_t last,
                               const HttpTimeouts& timeouts) override {
        HttpBackendOpenResult result;
        std::unique_lock<std::mutex> request_lock(request_mutex_);
        if (cancelled_.load(std::memory_order_acquire)) {
            result.error = HttpBackendError::Cancelled;
            return result;
        }
        if (session_ || !callback_.completed || !callback_.closed || !cancel_event_ ||
            timeouts.connect.count() > INT_MAX || timeouts.read.count() > INT_MAX) {
            result.error = HttpBackendError::TransportError;
            return result;
        }
        const std::wstring host = utf8_to_wide(url.host());
        const std::wstring target = utf8_to_wide(url.target());
        if (host.empty() || target.empty()) {
            result.error = HttpBackendError::MalformedResponse;
            return result;
        }
        connect_timeout_ = static_cast<DWORD>(timeouts.connect.count());
        read_timeout_ = static_cast<DWORD>(timeouts.read.count());

        // 底层异步执行；调用方同步等待，超时由事件等待控制。
        session_ = WinHttpOpen(L"MiniAV/0.1", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
        if (!session_)
            return failed(result, HttpBackendError::TransportError);
        connection_ = WinHttpConnect(session_, host.c_str(), url.port(), 0);
        if (!connection_)
            return failed(result, HttpBackendError::ConnectTimeout);
        request_ = WinHttpOpenRequest(connection_, L"GET", target.c_str(), L"HTTP/1.1",
                                      WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
        if (!request_)
            return failed(result, HttpBackendError::TransportError);

        // 超时绑定本请求。
        if (!WinHttpSetTimeouts(request_, static_cast<int>(connect_timeout_),
                                static_cast<int>(connect_timeout_), static_cast<int>(read_timeout_),
                                static_cast<int>(read_timeout_))) {
            return failed(result, HttpBackendError::TransportError);
        }

        const DWORD flags =
            WINHTTP_CALLBACK_FLAG_SEND_REQUEST | WINHTTP_CALLBACK_FLAG_SENDREQUEST_COMPLETE |
            WINHTTP_CALLBACK_FLAG_HEADERS_AVAILABLE | WINHTTP_CALLBACK_FLAG_DATA_AVAILABLE |
            WINHTTP_CALLBACK_FLAG_READ_COMPLETE | WINHTTP_CALLBACK_FLAG_REQUEST_ERROR |
            WINHTTP_CALLBACK_FLAG_HANDLES;
        if (WinHttpSetStatusCallback(request_, status_callback, flags, 0) ==
            WINHTTP_INVALID_STATUS_CALLBACK) {
            return failed(result, HttpBackendError::TransportError);
        }
        callback_registered_ = true;
        DWORD_PTR context = reinterpret_cast<DWORD_PTR>(&callback_);
        if (!WinHttpSetOption(request_, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context))) {
            return failed(result, HttpBackendError::TransportError);
        }
        context_set_ = true;

        DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        if (!WinHttpSetOption(request_, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy,
                              sizeof(redirect_policy))) {
            return failed(result, HttpBackendError::TransportError);
        }
        DWORD max_header_bytes = 32U * 1024U;
        if (!WinHttpSetOption(request_, WINHTTP_OPTION_MAX_RESPONSE_HEADER_SIZE, &max_header_bytes,
                              sizeof(max_header_bytes))) {
            return failed(result, HttpBackendError::TransportError);
        }
        DWORD receive_timeout = read_timeout_;
        if (!WinHttpSetOption(request_, WINHTTP_OPTION_RECEIVE_TIMEOUT, &receive_timeout,
                              sizeof(receive_timeout))) {
            return failed(result, HttpBackendError::TransportError);
        }
        const std::wstring headers = L"Range: bytes=" + std::to_wstring(first) + L"-" +
                                     std::to_wstring(last) + L"\r\nAccept-Encoding: identity";
        if (!WinHttpAddRequestHeaders(request_, headers.c_str(), static_cast<DWORD>(headers.size()),
                                      WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE)) {
            return failed(result, HttpBackendError::TransportError);
        }

        if (cancelled_.load(std::memory_order_acquire)) {
            result.error = HttpBackendError::Cancelled;
            return result;
        }
        prepare_wait();
        if (!WinHttpSendRequest(request_, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA,
                                0, 0, context) &&
            GetLastError() != ERROR_IO_PENDING) {
            return failed(result, HttpBackendError::ConnectTimeout);
        }
        request_lock.unlock();
        if (!wait_for(WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, connect_timeout_,
                      HttpBackendError::ConnectTimeout, result.error, result.system_error)) {
            return result;
        }

        prepare_wait();
        request_lock.lock();
        if (cancelled_.load(std::memory_order_acquire) || !request_) {
            result.error = HttpBackendError::Cancelled;
            return result;
        }
        if (!WinHttpReceiveResponse(request_, nullptr) && GetLastError() != ERROR_IO_PENDING) {
            return failed(result, HttpBackendError::ReadTimeout);
        }
        request_lock.unlock();
        if (!wait_for(WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, read_timeout_,
                      HttpBackendError::ReadTimeout, result.error, result.system_error)) {
            return result;
        }

        request_lock.lock();
        if (cancelled_.load(std::memory_order_acquire) || !request_) {
            result.error = HttpBackendError::Cancelled;
            return result;
        }
        DWORD status = 0;
        DWORD status_size = sizeof(status);
        if (!WinHttpQueryHeaders(request_, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                                 WINHTTP_NO_HEADER_INDEX)) {
            return failed(result, HttpBackendError::MalformedResponse);
        }
        result.http_status = static_cast<int>(status);
        for (const wchar_t* name : {L"Content-Range", L"Content-Length", L"Location",
                                    L"Content-Encoding", L"Transfer-Encoding"}) {
            if (!query_header_values(name, result.headers)) {
                return failed(result, HttpBackendError::MalformedResponse);
            }
        }
        result.error = HttpBackendError::None;
        return result;
    }

    // 读取部分正文。
    HttpBackendReadResult read_some(std::uint8_t* destination, std::size_t capacity) override {
        HttpBackendReadResult result;
        if (!destination || capacity == 0 || capacity > read_buffer_.size())
            return result;

        prepare_wait();
        {
            std::lock_guard<std::mutex> lock(request_mutex_);
            if (cancelled_.load(std::memory_order_acquire) || !request_) {
                result.error = HttpBackendError::Cancelled;
                return result;
            }
            if (!WinHttpQueryDataAvailable(request_, nullptr) && GetLastError() != ERROR_IO_PENDING) {
                return read_failed(result, GetLastError());
            }
        }
        if (!wait_for(WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE, read_timeout_,
                      HttpBackendError::ReadTimeout, result.error, result.system_error)) {
            if (result.system_error.value() == ERROR_WINHTTP_CONNECTION_ERROR) {
                result.error = HttpBackendError::None;
                result.eof = true;
            }
            return result;
        }
        DWORD available = 0;
        {
            std::lock_guard<std::mutex> lock(callback_.mutex);
            available = callback_.bytes;
        }
        if (available == 0) {
            result.error = HttpBackendError::None;
            result.eof = true;
            return result;
        }

        prepare_wait();
        {
            std::lock_guard<std::mutex> lock(request_mutex_);
            if (cancelled_.load(std::memory_order_acquire) || !request_) {
                result.error = HttpBackendError::Cancelled;
                return result;
            }
            if (!WinHttpReadData(request_, read_buffer_.data(),
                                 static_cast<DWORD>(std::min<std::size_t>(capacity, available)),
                                 nullptr) &&
                GetLastError() != ERROR_IO_PENDING) {
                return read_failed(result, GetLastError());
            }
        }
        if (!wait_for(WINHTTP_CALLBACK_STATUS_READ_COMPLETE, read_timeout_,
                      HttpBackendError::ReadTimeout, result.error, result.system_error)) {
            if (result.system_error.value() == ERROR_WINHTTP_CONNECTION_ERROR) {
                result.error = HttpBackendError::None;
                result.eof = true;
            }
            return result;
        }
        {
            std::lock_guard<std::mutex> lock(callback_.mutex);
            result.bytes_read = callback_.bytes;
        }
        if (result.bytes_read > capacity) {
            result.error = HttpBackendError::MalformedResponse;
            return result;
        }
        std::memcpy(destination, read_buffer_.data(), result.bytes_read);
        result.error = HttpBackendError::None;
        result.eof = result.bytes_read == 0;
        return result;
    }

    // 唤醒等待并关闭请求。
    void cancel() noexcept override {
        cancelled_.store(true, std::memory_order_release);
        if (cancel_event_)
            SetEvent(cancel_event_);
        close_request();
    }

  private:
    // 重置等待状态。
    void prepare_wait() {
        std::lock_guard<std::mutex> lock(callback_.mutex);
        callback_.status = 0;
        callback_.error = 0;
        callback_.bytes = 0;
        callback_.started_at = std::chrono::steady_clock::now();
        ResetEvent(callback_.completed);
    }

    // 等待指定回调或超时。
    bool wait_for(DWORD expected_status, DWORD timeout, HttpBackendError timeout_kind,
                  HttpBackendError& result_error, std::error_code& system_error) {
        std::chrono::steady_clock::time_point deadline;
        while (true) {
            if (cancelled_.load(std::memory_order_acquire)) {
                result_error = HttpBackendError::Cancelled;
                close_request();
                return false;
            }
            bool expired = false;
            {
                std::lock_guard<std::mutex> lock(callback_.mutex);
                deadline = callback_.started_at + std::chrono::milliseconds(timeout);
                // 请求发出后按响应头期限等待，不重置读取期限。
                if (callback_.request_sent &&
                    (expected_status == WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE ||
                     expected_status == WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE)) {
                    deadline = callback_.sent_at + std::chrono::milliseconds(read_timeout_);
                    timeout_kind = HttpBackendError::ReadTimeout;
                }
                if (callback_.status == expected_status && callback_.completed_at <= deadline) {
                    result_error = HttpBackendError::None;
                    return true;
                }
                if (callback_.status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR) {
                    const DWORD error =
                        callback_.error ? callback_.error : ERROR_WINHTTP_INTERNAL_ERROR;
                    result_error = map_error(error, timeout_kind);
                    system_error = {static_cast<int>(error), std::system_category()};
                    return false;
                }
                expired = std::chrono::steady_clock::now() >= deadline;
                ResetEvent(callback_.completed);
            }
            const auto now = std::chrono::steady_clock::now();
            if (expired || now >= deadline) {
                result_error = timeout_kind;
                system_error = {WAIT_TIMEOUT, std::system_category()};
                close_request();
                return false;
            }
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
            const HANDLE events[] = {cancel_event_, callback_.completed};
            const DWORD waited = WaitForMultipleObjects(2, events, FALSE,
                                                        static_cast<DWORD>(remaining.count()));
            if (waited == WAIT_OBJECT_0) {
                result_error = HttpBackendError::Cancelled;
                close_request();
                return false;
            }
            if (waited != WAIT_OBJECT_0 + 1 && waited != WAIT_TIMEOUT) {
                const DWORD error = GetLastError();
                result_error = HttpBackendError::TransportError;
                system_error = {static_cast<int>(error), std::system_category()};
                close_request();
                return false;
            }
        }
    }

    // 关闭请求并等待末次回调。
    void close_request() {
        bool wait_for_close = false;
        {
            std::lock_guard<std::mutex> lock(request_mutex_);
            if (request_) {
                HINTERNET closing = request_;
                request_ = nullptr;
                request_closing_ = callback_registered_ && context_set_;
                WinHttpCloseHandle(closing);
            }
            wait_for_close = request_closing_;
        }
        // 等待最后的句柄关闭回调，再释放回调状态和读缓冲。
        if (wait_for_close) {
            WaitForSingleObject(callback_.closed, INFINITE);
        }
    }

    // 构造请求失败结果。
    HttpBackendOpenResult failed(HttpBackendOpenResult result,
                                 HttpBackendError timeout_kind) const {
        const DWORD error = GetLastError();
        result.error = map_error(error, timeout_kind);
        result.system_error = {static_cast<int>(error), std::system_category()};
        return result;
    }

    // 构造读取失败结果。
    HttpBackendReadResult read_failed(HttpBackendReadResult result, DWORD error) const {
        result.system_error = {static_cast<int>(error), std::system_category()};
        if (error == ERROR_WINHTTP_CONNECTION_ERROR) {
            result.error = HttpBackendError::None;
            result.eof = true;
            return result;
        }
        result.error = map_error(error, HttpBackendError::ReadTimeout);
        return result;
    }

    // 逐项读取同名响应头。
    bool query_header_values(const wchar_t* name, std::vector<HttpHeaderField>& output) const {
        DWORD index = 0;
        while (true) {
            DWORD length = 0;
            DWORD queried_index = index;
            if (WinHttpQueryHeaders(request_, WINHTTP_QUERY_CUSTOM, const_cast<wchar_t*>(name),
                                    nullptr, &length, &queried_index))
                return false;
            const DWORD error = GetLastError();
            if (error == ERROR_WINHTTP_HEADER_NOT_FOUND)
                return true;
            if (error != ERROR_INSUFFICIENT_BUFFER || length == 0 || length > 32U * 1024U)
                return false;
            std::vector<wchar_t> buffer(length / sizeof(wchar_t) + 1, L'\0');
            DWORD capacity = static_cast<DWORD>(buffer.size() * sizeof(wchar_t));
            queried_index = index;
            if (!WinHttpQueryHeaders(request_, WINHTTP_QUERY_CUSTOM, const_cast<wchar_t*>(name),
                                     buffer.data(), &capacity, &queried_index))
                return false;
            const std::string value = wide_to_utf8(std::wstring(buffer.data()));
            const std::string key = wide_to_utf8(name);
            if (key.empty() || (value.empty() && buffer[0] != L'\0') || queried_index <= index)
                return false;
            output.push_back({key, value});
            index = queried_index;
        }
    }

    CallbackState callback_; // 回调状态。
    std::mutex request_mutex_; // 请求句柄锁。
    std::atomic<bool> cancelled_{false}; // 取消标志。
    HANDLE cancel_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr); // 取消事件。
    HINTERNET session_ = nullptr; // 会话句柄。
    HINTERNET connection_ = nullptr; // 连接句柄。
    HINTERNET request_ = nullptr; // 请求句柄。
    bool callback_registered_ = false; // 已注册回调。
    bool context_set_ = false; // 已绑定回调状态。
    bool request_closing_ = false; // 等待末次回调。
    DWORD connect_timeout_ = 0; // 连接超时。
    DWORD read_timeout_ = 0; // 读取超时。
    std::array<std::uint8_t, 16U * 1024U> read_buffer_{}; // 临时读缓冲。
};

} // 匿名命名空间

std::unique_ptr<IHttpRangeBackend> make_winhttp_range_backend() {
    return std::make_unique<WinHttpRangeBackend>();
}
