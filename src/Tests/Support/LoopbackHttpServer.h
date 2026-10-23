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
};

struct LoopbackHttpReply {
    std::vector<LoopbackHttpChunk> chunks;
};

using LoopbackHttpHandler = std::function<LoopbackHttpReply(const std::string&, std::size_t)>;

class LoopbackHttpServer {
  public:
    LoopbackHttpServer(LoopbackHttpHandler handler, std::size_t expected_connections);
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

} // namespace miniav::test
