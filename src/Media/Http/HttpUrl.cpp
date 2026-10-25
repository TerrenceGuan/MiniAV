#include "Media/Http/HttpUrl.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <string_view>

namespace {

// 转换单个字母大小写。
char ascii_lower(char value) {
    if (value >= 'A' && value <= 'Z') {
        return static_cast<char>(value - 'A' + 'a');
    }
    return value;
}

// 转换整段文本大小写。
std::string lowercase(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), ascii_lower);
    return value;
}

// 检查地址非法字符。
bool contains_invalid_url_byte(std::string_view text) {
    for (const unsigned char value : text) {
        if (value <= 0x20U || value == 0x7fU || value == '\\') {
            return true;
        }
    }
    return false;
}

// 检查十六进制字符。
bool is_hex_digit(char value) {
    return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f') ||
           (value >= 'A' && value <= 'F');
}

// 校验四段数字地址。
bool valid_ipv4(std::string_view text) {
    std::size_t cursor = 0;
    for (int index = 0; index < 4; ++index) {
        const auto dot = text.find('.', cursor);
        const auto end = dot == std::string_view::npos ? text.size() : dot;
        const auto token = text.substr(cursor, end - cursor);
        if (token.empty() || token.size() > 3 || (token.size() > 1 && token.front() == '0')) {
            return false;
        }
        unsigned value = 0;
        for (const char digit : token) {
            if (digit < '0' || digit > '9') {
                return false;
            }
            value = value * 10U + static_cast<unsigned>(digit - '0');
        }
        if (value > 255 || (index == 3) != (dot == std::string_view::npos)) {
            return false;
        }
        cursor = end + 1;
    }
    return true;
}

// 统计冒号分组。
bool count_ipv6_groups(std::string_view text, bool allow_ipv4, unsigned& groups) {
    if (text.empty()) {
        return true;
    }
    std::size_t cursor = 0;
    while (cursor < text.size()) {
        const auto colon = text.find(':', cursor);
        const auto end = colon == std::string_view::npos ? text.size() : colon;
        const auto token = text.substr(cursor, end - cursor);
        if (token.find('.') != std::string_view::npos) {
            if (!allow_ipv4 || end != text.size() || !valid_ipv4(token)) {
                return false;
            }
            groups += 2;
        } else {
            if (token.empty() || token.size() > 4 ||
                !std::all_of(token.begin(), token.end(), is_hex_digit)) {
                return false;
            }
            ++groups;
        }
        if (end == text.size()) {
            return true;
        }
        cursor = end + 1;
        if (cursor == text.size()) {
            return false;
        }
    }
    return true;
}

// 校验冒号地址。
bool valid_ipv6(std::string_view host) {
    unsigned groups = 0;
    const auto compression = host.find("::");
    if (compression == std::string_view::npos) {
        return count_ipv6_groups(host, true, groups) && groups == 8;
    }
    if (host.find("::", compression + 2) != std::string_view::npos) {
        return false;
    }
    return count_ipv6_groups(host.substr(0, compression), false, groups) &&
           count_ipv6_groups(host.substr(compression + 2), true, groups) && groups < 8;
}

// 校验主机名。
bool valid_host(std::string_view host, bool ipv6_literal) {
    if (host.empty()) {
        return false;
    }
    if (ipv6_literal) {
        return valid_ipv6(host);
    }

    for (const unsigned char value : host) {
        const bool alpha_numeric = (value >= 'a' && value <= 'z') ||
                                   (value >= 'A' && value <= 'Z') || (value >= '0' && value <= '9');
        const bool common = value == '.' || value == '-';
        if (!alpha_numeric && !common) {
            return false;
        }
    }
    return true;
}

// 解析端口号。
bool parse_port(std::string_view text, std::uint16_t& port) {
    if (text.empty()) {
        return false;
    }

    std::uint32_t value = 0;
    for (const char character : text) {
        if (character < '0' || character > '9') {
            return false;
        }
        value = value * 10U + static_cast<std::uint32_t>(character - '0');
        if (value > std::numeric_limits<std::uint16_t>::max()) {
            return false;
        }
    }

    if (value == 0) {
        return false;
    }
    port = static_cast<std::uint16_t>(value);
    return true;
}

// 规范化路径。
std::string normalize_path(std::string_view path) {
    // 移除点路径段，保留空路径段和末尾目录斜杠。
    std::string input(path);
    std::string result;
    auto remove_last_segment = [&result]() {
        const auto slash = result.rfind('/');
        result.erase(slash == std::string::npos ? 0 : slash);
    };
    while (!input.empty()) {
        if (input.rfind("../", 0) == 0) {
            input.erase(0, 3);
        } else if (input.rfind("./", 0) == 0) {
            input.erase(0, 2);
        } else if (input.rfind("/./", 0) == 0 || input == "/.") {
            input.replace(0, 3, "/");
        } else if (input.rfind("/../", 0) == 0 || input == "/..") {
            input.replace(0, 4, "/");
            remove_last_segment();
        } else if (input == "." || input == "..") {
            input.clear();
        } else {
            const auto slash = input.find('/', input.front() == '/' ? 1 : 0);
            const auto count = slash == std::string::npos ? input.size() : slash;
            result.append(input, 0, count);
            input.erase(0, count);
        }
    }
    return result;
}

// 生成请求目标。
bool build_target(std::string_view path_and_query, std::string& target) {
    if (path_and_query.empty()) {
        target = "/";
        return true;
    }
    if (contains_invalid_url_byte(path_and_query) ||
        path_and_query.find('#') != std::string_view::npos) {
        return false;
    }
    for (std::size_t index = 0; index < path_and_query.size(); ++index) {
        if (path_and_query[index] == '%') {
            if (index + 2 >= path_and_query.size() || !is_hex_digit(path_and_query[index + 1]) ||
                !is_hex_digit(path_and_query[index + 2])) {
                return false;
            }
            index += 2;
        }
    }

    const std::size_t query = path_and_query.find('?');
    std::string_view path = path_and_query.substr(0, query);
    const std::string_view suffix =
        query == std::string_view::npos ? std::string_view{} : path_and_query.substr(query);

    if (path.empty()) {
        path = "/";
    }
    if (path.front() != '/') {
        return false;
    }

    target = normalize_path(path);
    target.append(suffix.begin(), suffix.end());
    return true;
}

// 校验协议名称。
bool valid_scheme(std::string_view scheme) {
    if (scheme.empty() || !((scheme.front() >= 'A' && scheme.front() <= 'Z') ||
                            (scheme.front() >= 'a' && scheme.front() <= 'z'))) {
        return false;
    }
    for (const char character : scheme) {
        const char lower = ascii_lower(character);
        if (!((lower >= 'a' && lower <= 'z') || (character >= '0' && character <= '9') ||
              character == '+' || character == '-' || character == '.')) {
            return false;
        }
    }
    return true;
}

} // 匿名命名空间

HttpUrlError HttpUrl::parse(const std::string& text, HttpUrl& result) {
    if (text.empty() || contains_invalid_url_byte(text) || text.find('#') != std::string::npos) {
        return HttpUrlError::InvalidUrl;
    }
    //提取并校验协议
    const std::size_t scheme_end = text.find("://");
    if (scheme_end == std::string::npos || !valid_scheme(text.substr(0, scheme_end))) {
        return HttpUrlError::InvalidUrl;
    }
    const std::string scheme = lowercase(text.substr(0, scheme_end));
    if (scheme != "http") {
        return HttpUrlError::UnsupportedScheme;
    }
    //拆分主机部分（authority）与路径部分
    const std::size_t authority_start = scheme_end + 3;
    const std::size_t authority_end = text.find_first_of("/?", authority_start);
    const std::string authority = text.substr(
        authority_start,
        authority_end == std::string::npos ? std::string::npos : authority_end - authority_start);
    if (authority.empty() || authority.find('@') != std::string::npos) {
        return HttpUrlError::InvalidUrl;
    }
    //解析 authority：提取 host 和 port
    HttpUrl parsed;
    std::string port_text;

    // 冒号地址。
    if (authority.front() == '[') {
        const std::size_t close = authority.find(']');
        if (close == std::string::npos) {
            return HttpUrlError::InvalidUrl;
        }
        parsed.host_ = authority.substr(1, close - 1);
        parsed.ipv6_literal_ = true;

        const std::string remainder = authority.substr(close + 1);
        if (!remainder.empty()) {
            if (remainder.front() != ':' || remainder.size() == 1) {
                return HttpUrlError::InvalidUrl;
            }
            port_text = remainder.substr(1);
            parsed.explicit_port_ = true;
        }
    }
    //其他域名
    else {
        const std::size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            if (authority.find(':') != colon) {
                return HttpUrlError::InvalidUrl;
            }
            parsed.host_ = authority.substr(0, colon);
            port_text = authority.substr(colon + 1);
            parsed.explicit_port_ = true;
        } else {
            parsed.host_ = authority;
        }
    }
    //主机名规范化 + 合法性校验
    parsed.host_ = lowercase(parsed.host_);
    if (!valid_host(parsed.host_, parsed.ipv6_literal_)) {
        return HttpUrlError::InvalidUrl;
    }
    //端口解析
    if (parsed.explicit_port_ && !parse_port(port_text, parsed.port_)) {
        return HttpUrlError::InvalidUrl;
    }
    //解析路径 + 查询串，生成 target
    const std::string path_and_query =
        authority_end == std::string::npos ? std::string{} : text.substr(authority_end);
    if (!build_target(path_and_query, parsed.target_)) {
        return HttpUrlError::InvalidUrl;
    }

    result = std::move(parsed);
    return HttpUrlError::None;
}

HttpUrlError HttpUrl::resolve(const HttpUrl& base, const std::string& location, HttpUrl& result) {
    if (location.empty() || contains_invalid_url_byte(location) ||
        location.find('#') != std::string::npos) {
        return HttpUrlError::InvalidUrl;
    }
    //分类型处理跳转地址
    //协议相对路径（`//` 开头）
    if (location.rfind("//", 0) == 0) {
        return parse("http:" + location, result);
    }
    //绝对 URL
    const std::size_t colon = location.find(':');
    const std::size_t slash_or_query = location.find_first_of("/?");
    if (colon != std::string::npos &&
        (slash_or_query == std::string::npos || colon < slash_or_query)) {
        if (!valid_scheme(std::string_view(location).substr(0, colon))) {
            return HttpUrlError::InvalidUrl;
        }
        if (lowercase(location.substr(0, colon)) != "http") {
            return HttpUrlError::UnsupportedScheme;
        }
        return parse(location, result);
    }
    //同域名相对路径
    HttpUrl resolved = base;
    std::string combined;
    if (location.front() == '/') {//绝对路径
        combined = location;
    } else if (location.front() == '?') {//纯查询串
        const std::size_t query = base.target_.find('?');
        combined = base.target_.substr(0, query);
        combined += location;
    } else {//相对路径
        const std::size_t query = base.target_.find('?');
        const std::string base_path = base.target_.substr(0, query);
        const std::size_t slash = base_path.rfind('/');
        combined = slash == std::string::npos ? "/" : base_path.substr(0, slash + 1);
        combined += location;
    }
    //规范化路径 + 校验
    if (!build_target(combined, resolved.target_)) {
        return HttpUrlError::InvalidUrl;
    }
    result = std::move(resolved);
    return HttpUrlError::None;
}

const std::string& HttpUrl::host() const noexcept {
    return host_;
}

std::uint16_t HttpUrl::port() const noexcept {
    return port_;
}

const std::string& HttpUrl::target() const noexcept {
    return target_;
}

std::string HttpUrl::host_header() const {
    std::string result = ipv6_literal_ ? "[" + host_ + "]" : host_;
    if (explicit_port_ || port_ != 80) {
        result += ':';
        result += std::to_string(port_);
    }
    return result;
}

std::string HttpUrl::canonical() const {
    std::string result = "http://";
    result += ipv6_literal_ ? "[" + host_ + "]" : host_;
    if (port_ != 80) {
        result += ':';
        result += std::to_string(port_);
    }
    result += target_;
    return result;
}
