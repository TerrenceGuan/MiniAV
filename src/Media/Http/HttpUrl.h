#pragma once

#include <cstdint>
#include <string>

enum class HttpUrlError { None, InvalidUrl, UnsupportedScheme };

class HttpUrl {
  public:
    static HttpUrlError parse(const std::string& text, HttpUrl& result);
    static HttpUrlError resolve(const HttpUrl& base, const std::string& location, HttpUrl& result);

    const std::string& host() const noexcept;
    std::uint16_t port() const noexcept;
    const std::string& target() const noexcept;
    std::string host_header() const;
    std::string canonical() const;

  private:
    std::string host_;
    std::uint16_t port_ = 80;
    std::string target_ = "/";
    bool explicit_port_ = false;
    bool ipv6_literal_ = false;
};
