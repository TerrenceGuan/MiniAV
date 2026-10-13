#include "Common/WindowsUtf8.h"

#ifdef _WIN32

#include <windows.h>

#include <limits>

namespace miniav
{

std::optional<std::string> wide_to_utf8(std::wstring_view value) noexcept
{
    if(value.empty())
    {
        return std::string{};
    }

    if(value.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
    {
        return std::nullopt;
    }

    const int wide_length = static_cast<int>(value.size());
    const int utf8_length = WideCharToMultiByte(
        CP_UTF8,
        WC_ERR_INVALID_CHARS,
        value.data(),
        wide_length,
        nullptr,
        0,
        nullptr,
        nullptr);

    if(utf8_length <= 0)
    {
        return std::nullopt;
    }

    std::string result(static_cast<std::size_t>(utf8_length), '\0');
    const int converted = WideCharToMultiByte(
        CP_UTF8,
        WC_ERR_INVALID_CHARS,
        value.data(),
        wide_length,
        result.data(),
        utf8_length,
        nullptr,
        nullptr);

    if(converted != utf8_length)
    {
        return std::nullopt;
    }

    return result;
}

}

#endif
