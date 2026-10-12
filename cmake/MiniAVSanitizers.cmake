include_guard(GLOBAL)

include(CheckCXXSourceCompiles)
include(CMakePushCheckState)

function(miniav_configure_sanitizers target_name)
    add_library(${target_name} INTERFACE)

    if(NOT MINIAV_ENABLE_ASAN AND NOT MINIAV_ENABLE_UBSAN)
        return()
    endif()

    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
        message(
            FATAL_ERROR
            "MiniAV sanitizers require GCC or Clang. "
            "The active C++ compiler is '${CMAKE_CXX_COMPILER_ID}'."
        )
    endif()

    if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        message(
            FATAL_ERROR
            "MiniAV sanitizers require the GNU-style GCC/Clang frontend. "
            "clang-cl and MSVC are not supported by these options."
        )
    endif()

    set(miniav_enabled_sanitizers)

    if(MINIAV_ENABLE_ASAN)
        list(APPEND miniav_enabled_sanitizers address)
    endif()

    if(MINIAV_ENABLE_UBSAN)
        list(APPEND miniav_enabled_sanitizers undefined)
    endif()

    list(JOIN miniav_enabled_sanitizers "," miniav_sanitizer_list)
    set(miniav_sanitize_flag "-fsanitize=${miniav_sanitizer_list}")

    string(
        MAKE_C_IDENTIFIER
        "${CMAKE_CXX_COMPILER_ID}_${CMAKE_CXX_COMPILER_VERSION}_${miniav_sanitizer_list}"
        miniav_sanitizer_check_suffix
    )
    set(
        miniav_sanitizer_check_variable
        "MINIAV_SANITIZERS_SUPPORTED_${miniav_sanitizer_check_suffix}"
    )

    cmake_push_check_state(RESET)
    set(CMAKE_REQUIRED_FLAGS "${miniav_sanitize_flag}")
    set(CMAKE_REQUIRED_LINK_OPTIONS "${miniav_sanitize_flag}")
    unset(${miniav_sanitizer_check_variable} CACHE)
    check_cxx_source_compiles(
        [[
        int main(int argc, char** argv)
        {
            volatile int index = argc;
            volatile int divisor = argc - 1;
            int values[2] = {0, 1};
            return values[index] / divisor + (argv == nullptr ? 1 : 0);
        }
        ]]
        ${miniav_sanitizer_check_variable}
    )
    cmake_pop_check_state()

    if(NOT ${miniav_sanitizer_check_variable})
        message(
            FATAL_ERROR
            "The active ${CMAKE_CXX_COMPILER_ID} compiler cannot compile and "
            "link with '${miniav_sanitize_flag}'. Install its sanitizer "
            "runtime libraries or use another supported GCC/Clang toolchain."
        )
    endif()

    target_compile_options(
        ${target_name}
        INTERFACE
        "${miniav_sanitize_flag}"
        -fno-omit-frame-pointer
    )

    if(MINIAV_ENABLE_UBSAN)
        target_compile_options(
            ${target_name}
            INTERFACE
            -fno-sanitize-recover=undefined
        )
    endif()

    target_link_options(
        ${target_name}
        INTERFACE
        "${miniav_sanitize_flag}"
    )

    message(STATUS "MiniAV sanitizers enabled: ${miniav_sanitizer_list}")
endfunction()
