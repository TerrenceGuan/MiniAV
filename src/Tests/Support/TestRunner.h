#pragma once

#include <cstddef>
#include <iostream>

namespace miniav::test
{

struct TestCase
{
    const char* name = nullptr;
    bool (*run)() = nullptr;
};

template<std::size_t Size>
int run_test_cases(
    const char* suite_name,
    const TestCase (&tests)[Size])
{
    std::size_t failures = 0;

    for(const TestCase& test : tests)
    {
        std::cout << "[ RUN      ] " << test.name << '\n';

        if(test.run == nullptr || !test.run())
        {
            ++failures;
            std::cerr << "[  FAILED  ] " << test.name << '\n';
            continue;
        }

        std::cout << "[       OK ] " << test.name << '\n';
    }

    if(failures != 0)
    {
        std::cerr
            << suite_name << ": " << failures << " of " << Size
            << " test cases failed\n";
        return 1;
    }

    std::cout << suite_name << ": all " << Size << " test cases passed\n";
    return 0;
}

} // namespace miniav::test
