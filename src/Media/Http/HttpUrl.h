#pragma once

#include <cstdint>
#include <string>

// 地址解析错误。
enum class HttpUrlError { None, InvalidUrl, UnsupportedScheme };

// 请求地址及跳转解析。
class HttpUrl {
  public:
    // 解析完整地址。
    static HttpUrlError parse(const std::string& text, HttpUrl& result);
    // 解析跳转地址。
    static HttpUrlError resolve(const HttpUrl& base, const std::string& location, HttpUrl& result);

    // 主机名。
    const std::string& host() const noexcept;
    // 端口号。
    std::uint16_t port() const noexcept;
    // 请求路径及查询。
    const std::string& target() const noexcept;
    // 请求头中的主机值。
    std::string host_header() const;
    // 规范化地址。
    std::string canonical() const;

  private:
    std::string host_; // 主机名。
    std::uint16_t port_ = 80; // 端口号。
    std::string target_ = "/"; // 请求目标。
    bool explicit_port_ = false; // 是否显式指定端口。
    bool ipv6_literal_ = false; // 是否为地址字面量。
};
