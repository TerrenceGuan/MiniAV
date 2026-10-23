#include "Media/Http/HttpResponseParser.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <string_view>

namespace {

bool is_token_character(unsigned char value) {
    if ((value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
        (value >= '0' && value <= '9')) {
        return true;
    }

    switch (value) {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case '`':
    case '|':
    case '~':
        return true;
    default:
        return false;
    }
}

std::string lowercase(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (const char character : text) {
        if (character >= 'A' && character <= 'Z') {
            result.push_back(static_cast<char>(character - 'A' + 'a'));
        } else {
            result.push_back(character);
        }
    }
    return result;
}

std::string trim_ows(std::string_view text) {
    std::size_t first = 0;
    while (first < text.size() && (text[first] == ' ' || text[first] == '\t')) {
        ++first;
    }

    std::size_t last = text.size();
    while (last > first && (text[last - 1] == ' ' || text[last - 1] == '\t')) {
        --last;
    }
    return std::string(text.substr(first, last - first));
}

bool contains_invalid_field_value(std::string_view text) {
    for (const unsigned char value : text) {
        if ((value < 0x20U && value != '\t') || value == 0x7fU) {
            return true;
        }
    }
    return false;
}

} // namespace

HttpResponseParser::HttpResponseParser(std::size_t max_header_bytes)
    : max_header_bytes_(max_header_bytes) {}

HttpResponseParseStatus HttpResponseParser::consume(const std::uint8_t* data, std::size_t size) {
    if (status_ != HttpResponseParseStatus::NeedMore) {
        return status_;
    }
    if (size != 0 && data == nullptr) {
        status_ = HttpResponseParseStatus::Error;
        error_ = HttpResponseParseError::MalformedHeader;
        return status_;
    }
    if (size > std::numeric_limits<std::size_t>::max() - buffer_.size()) {
        status_ = HttpResponseParseStatus::Error;
        error_ = HttpResponseParseError::HeaderTooLarge;
        return status_;
    }

    if (size != 0) {
        buffer_.insert(buffer_.end(), data, data + size);
    }
    const std::uint8_t delimiter[] = {'\r', '\n', '\r', '\n'};
    const auto found =
        std::search(buffer_.begin(), buffer_.end(), std::begin(delimiter), std::end(delimiter));

    if (found == buffer_.end()) {
        if (buffer_.size() > max_header_bytes_) {
            status_ = HttpResponseParseStatus::Error;
            error_ = HttpResponseParseError::HeaderTooLarge;
        }
        return status_;
    }

    const std::size_t header_end = static_cast<std::size_t>(std::distance(buffer_.begin(), found));
    if (header_end + 4 > max_header_bytes_) {
        status_ = HttpResponseParseStatus::Error;
        error_ = HttpResponseParseError::HeaderTooLarge;
        return status_;
    }

    if (!parse_complete_header(header_end)) {
        status_ = HttpResponseParseStatus::Error;
        return status_;
    }

    const auto body_begin = found + 4;
    response_.body_prefix.assign(body_begin, buffer_.end());
    status_ = HttpResponseParseStatus::Complete;
    return status_;
}

HttpResponseParseStatus HttpResponseParser::status() const noexcept {
    return status_;
}

HttpResponseParseError HttpResponseParser::error() const noexcept {
    return error_;
}

const HttpResponseHead& HttpResponseParser::response() const noexcept {
    return response_;
}

bool HttpResponseParser::parse_complete_header(std::size_t header_end) {
    const std::string_view header(reinterpret_cast<const char*>(buffer_.data()), header_end);
    const std::size_t first_line_end = header.find("\r\n");
    const std::string_view status_line = header.substr(0, first_line_end);
    if (contains_invalid_field_value(status_line)) {
        error_ = HttpResponseParseError::MalformedStatusLine;
        return false;
    }

    const std::size_t first_space = status_line.find(' ');
    if (first_space == std::string_view::npos) {
        error_ = HttpResponseParseError::MalformedStatusLine;
        return false;
    }

    response_.version = std::string(status_line.substr(0, first_space));
    if (response_.version != "HTTP/1.1" && response_.version != "HTTP/1.0") {
        error_ = HttpResponseParseError::MalformedStatusLine;
        return false;
    }

    const std::size_t code_start = first_space + 1;
    if (code_start + 3 >= status_line.size()) {
        error_ = HttpResponseParseError::MalformedStatusLine;
        return false;
    }
    const std::string_view code = status_line.substr(code_start, 3);
    if (!std::all_of(code.begin(), code.end(),
                     [](char character) { return character >= '0' && character <= '9'; }) ||
        (code_start + 3 < status_line.size() && status_line[code_start + 3] != ' ')) {
        error_ = HttpResponseParseError::MalformedStatusLine;
        return false;
    }
    response_.status_code = (code[0] - '0') * 100 + (code[1] - '0') * 10 + (code[2] - '0');

    std::size_t cursor =
        first_line_end == std::string_view::npos ? header.size() : first_line_end + 2;
    while (cursor < header.size()) {
        const std::size_t line_end = header.find("\r\n", cursor);
        const std::size_t actual_end =
            line_end == std::string_view::npos ? header.size() : line_end;
        const std::string_view line = header.substr(cursor, actual_end - cursor);

        if (line.empty() || line.front() == ' ' || line.front() == '\t') {
            error_ = HttpResponseParseError::MalformedHeader;
            return false;
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0) {
            error_ = HttpResponseParseError::MalformedHeader;
            return false;
        }

        const std::string_view name = line.substr(0, colon);
        if (!std::all_of(name.begin(), name.end(), [](char character) {
                return is_token_character(static_cast<unsigned char>(character));
            })) {
            error_ = HttpResponseParseError::MalformedHeader;
            return false;
        }

        const std::string_view raw_value = line.substr(colon + 1);
        if (contains_invalid_field_value(raw_value)) {
            error_ = HttpResponseParseError::MalformedHeader;
            return false;
        }
        response_.headers.push_back({lowercase(name), trim_ows(raw_value)});

        if (line_end == std::string_view::npos) {
            break;
        }
        cursor = line_end + 2;
    }
    return true;
}
