#include "Media/Http/HttpRangeClient.h"
#include "Media/Http/WinsockTcpTransport.h"
#include "Tests/Support/TestRunner.h"

#include <chrono>
#include <iostream>
#include <winsock2.h>
#include <ws2tcpip.h>

namespace {

using namespace std::chrono_literals;

enum class DnsMode { Pending, ImmediateError, CompletedError };

struct DnsState {
    DnsMode mode = DnsMode::Pending;
    OVERLAPPED* operation = nullptr;
    WSAEVENT event = WSA_INVALID_EVENT;
    int started = 0;
    int cancelled = 0;
    int reaped = 0;
    bool cancelled_before_reap = true;
};

DnsState state;

int WSAAPI start_lookup(PCWSTR, PCWSTR, DWORD, LPGUID, const ADDRINFOEXW*, PADDRINFOEXW* result,
                        PTIMEVAL, LPOVERLAPPED operation, LPLOOKUPSERVICE_COMPLETION_ROUTINE,
                        LPHANDLE handle) {
    ++state.started;
    *result = nullptr;
    if (state.mode == DnsMode::ImmediateError) {
        return WSAHOST_NOT_FOUND;
    }
    if (operation == nullptr || operation->hEvent == nullptr || handle == nullptr) {
        return WSAEINVAL;
    }
    state.operation = operation;
    state.event = operation->hEvent;
    *handle = reinterpret_cast<HANDLE>(&state);
    if (state.mode == DnsMode::CompletedError) {
        WSASetEvent(state.event);
    }
    return WSA_IO_PENDING;
}

int WSAAPI cancel_lookup(LPHANDLE handle) {
    if (*handle != reinterpret_cast<HANDLE>(&state)) {
        return WSA_INVALID_HANDLE;
    }
    ++state.cancelled;
    *handle = nullptr;
    return WSASetEvent(state.event) ? 0 : WSAGetLastError();
}

int WSAAPI lookup_result(LPOVERLAPPED operation) {
    ++state.reaped;
    state.cancelled_before_reap = state.mode != DnsMode::Pending || state.cancelled == 1;
    if (operation != state.operation) {
        return WSAEINVAL;
    }
    return state.mode == DnsMode::Pending ? WSA_E_CANCELLED : WSAHOST_NOT_FOUND;
}

bool test_pending_dns_obeys_connect_timeout() {
    state = {};
    WinsockTcpTransport transport;
    const auto start = std::chrono::steady_clock::now();
    const auto result = transport.connect("controlled.test", 80, 30ms);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    std::cout << "pending DNS connect timeout elapsed_ms="
              << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << '\n';
    return result.status == HttpTransportStatus::Timeout && elapsed >= 20ms && elapsed < 1s &&
           state.started == 1 && state.cancelled == 1 && state.reaped == 1 &&
           state.cancelled_before_reap && !WSASetEvent(state.event);
}

bool test_pending_dns_obeys_total_timeout() {
    state = {};
    HttpRangeRequest request;
    request.url = "http://controlled.test/clip";
    request.last_byte = 3;
    request.timeouts.connect = 3s;
    request.timeouts.total = 25ms;
    HttpRangeClient client;
    const auto start = std::chrono::steady_clock::now();
    const auto result = client.get(request);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    std::cout << "pending DNS total timeout elapsed_ms="
              << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << '\n';
    return result.error == HttpRangeError::TotalTimeout && elapsed < 1s &&
           result.response.body.empty() && state.cancelled == 1 && state.reaped == 1 &&
           state.cancelled_before_reap && !WSASetEvent(state.event);
}

bool test_dns_error_is_not_timeout() {
    for (const auto mode : {DnsMode::ImmediateError, DnsMode::CompletedError}) {
        state = {};
        state.mode = mode;
        WinsockTcpTransport transport;
        const auto result = transport.connect("controlled.test", 80, 1s);
        if (result.status != HttpTransportStatus::Error ||
            result.error.value() != WSAHOST_NOT_FOUND || state.cancelled != 0 ||
            state.reaped != (mode == DnsMode::CompletedError ? 1 : 0)) {
            return false;
        }
    }
    return true;
}

bool test_repeated_dns_timeout_releases_event() {
    for (int iteration = 0; iteration < 20; ++iteration) {
        state = {};
        WinsockTcpTransport transport;
        const auto result = transport.connect("controlled.test", 80, 2ms);
        if (result.status != HttpTransportStatus::Timeout || state.cancelled != 1 ||
            state.reaped != 1 || !state.cancelled_before_reap || WSASetEvent(state.event)) {
            return false;
        }
    }
    return true;
}

} // namespace

// This isolated MinGW test executable binds just the three DNS import slots to
// deterministic stand-ins. The actual production transport object and native
// Winsock event waits/cleanup are used unchanged. No public DNS or HTTP service
// is required, and the regular http_range executable still uses the real APIs.
extern "C" {
decltype(&GetAddrInfoExW) __imp_GetAddrInfoExW = start_lookup;
using CancelLookup = int(WSAAPI*)(LPHANDLE);
using LookupResult = int(WSAAPI*)(LPOVERLAPPED);
CancelLookup __imp_GetAddrInfoExCancel = cancel_lookup;
LookupResult __imp_GetAddrInfoExOverlappedResult = lookup_result;
}

int main() {
    const miniav::test::TestCase tests[] = {
        {"pending DNS connect deadline", test_pending_dns_obeys_connect_timeout},
        {"pending DNS total deadline", test_pending_dns_obeys_total_timeout},
        {"DNS error classification", test_dns_error_is_not_timeout},
        {"repeated DNS timeout event cleanup", test_repeated_dns_timeout_releases_event}};
    return miniav::test::run_test_cases("WinsockDnsDeadline", tests);
}
