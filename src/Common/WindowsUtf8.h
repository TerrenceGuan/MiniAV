#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace miniav
{

std::optional<std::string> wide_to_utf8(std::wstring_view value) noexcept;

}
