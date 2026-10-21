#include "Common/WindowsUtf8.h"

#include <iostream>

int main()
{
    const auto empty = miniav::wide_to_utf8(L"");

    if(!empty.has_value() || !empty->empty())
    {
        std::cerr << "Empty UTF-16 input did not produce an empty string\n";
        return 1;
    }

    const auto converted = miniav::wide_to_utf8(L"D:\\媒体资料\\示例 文件.mp4");

    if(!converted.has_value() ||
       *converted != u8"D:\\媒体资料\\示例 文件.mp4")
    {
        std::cerr << "UTF-16 to UTF-8 conversion failed\n";
        return 1;
    }

    const wchar_t invalid_surrogate[] = {0xD800, 0};

    if(miniav::wide_to_utf8(invalid_surrogate).has_value())
    {
        std::cerr << "Invalid UTF-16 was accepted\n";
        return 1;
    }

    std::cout << "Windows UTF-8 path conversion passed\n";
    return 0;
}
