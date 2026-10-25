#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace miniav::test {

struct LoopbackHttpChunk {
    std::string bytes;
    std::chrono::milliseconds delay_before{0};
    std::function<void()> before_send{}; // 测试门控。
};

struct LoopbackHttpReply {
    std::vector<LoopbackHttpChunk> chunks;
    std::function<void()> after_send{}; // 响应结束通知。
    bool reset_after_send = false; // 测试专用：发送后以 TCP RST 断开。
};

using LoopbackHttpHandler = std::function<LoopbackHttpReply(const std::string&, std::size_t)>;

class LoopbackHttpServer {
  public:
    LoopbackHttpServer(LoopbackHttpHandler handler, std::size_t expected_connections,
                       bool concurrent = false);
    ~LoopbackHttpServer();

    LoopbackHttpServer(const LoopbackHttpServer&) = delete;
    LoopbackHttpServer& operator=(const LoopbackHttpServer&) = delete;

    bool valid() const noexcept;
    std::uint16_t port() const noexcept;
    std::string error() const;

  private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // 测试命名空间
