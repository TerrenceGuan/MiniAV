#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

enum class HttpResponseParseStatus { NeedMore, Complete, Error };

enum class HttpResponseParseError { None, HeaderTooLarge, MalformedStatusLine, MalformedHeader };

struct HttpHeader {
    std::string name;
    std::string value;
};

struct HttpResponseHead {
    std::string version;
    int status_code = 0;
    std::vector<HttpHeader> headers;
    std::vector<std::uint8_t> body_prefix;
};

class HttpResponseParser {
  public:
    explicit HttpResponseParser(std::size_t max_header_bytes);

    HttpResponseParseStatus consume(const std::uint8_t* data, std::size_t size);

    HttpResponseParseStatus status() const noexcept;
    HttpResponseParseError error() const noexcept;
    const HttpResponseHead& response() const noexcept;

  private:
    bool parse_complete_header(std::size_t header_end);

    std::size_t max_header_bytes_ = 0;
    std::vector<std::uint8_t> buffer_;
    HttpResponseParseStatus status_ = HttpResponseParseStatus::NeedMore;
    HttpResponseParseError error_ = HttpResponseParseError::None;
    HttpResponseHead response_;
};
