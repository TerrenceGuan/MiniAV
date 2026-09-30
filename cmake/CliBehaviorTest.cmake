if(NOT DEFINED PROGRAM OR NOT EXISTS "${PROGRAM}")
    message(FATAL_ERROR "MiniAV executable does not exist: ${PROGRAM}")
endif()

if(NOT DEFINED WORK_DIR)
    message(FATAL_ERROR "WORK_DIR is required")
endif()

file(MAKE_DIRECTORY "${WORK_DIR}")
set(INVALID_MEDIA "${WORK_DIR}/invalid media.txt")
file(WRITE "${INVALID_MEDIA}" "This is not a media file.\n")

function(assert_exit case_name expected_exit)
    execute_process(
        COMMAND "${PROGRAM}" ${ARGN}
        RESULT_VARIABLE actual_exit
        OUTPUT_VARIABLE stdout
        ERROR_VARIABLE stderr
        TIMEOUT 15
    )

    if(NOT "${actual_exit}" STREQUAL "${expected_exit}")
        message(
            FATAL_ERROR
            "${case_name}: expected exit ${expected_exit}, got ${actual_exit}\n"
            "stdout:\n${stdout}\nstderr:\n${stderr}"
        )
    endif()

    set(LAST_STDOUT "${stdout}" PARENT_SCOPE)
    set(LAST_STDERR "${stderr}" PARENT_SCOPE)
endfunction()

assert_exit("help" 0 --help)
if(NOT LAST_STDOUT MATCHES "Usage:")
    message(FATAL_ERROR "help: usage text was not printed")
endif()

assert_exit("short help" 0 -h)
assert_exit("version" 0 --version)
if(NOT LAST_STDOUT MATCHES "MiniAV ${EXPECTED_VERSION}")
    message(FATAL_ERROR "version: unexpected output: ${LAST_STDOUT}")
endif()

assert_exit("missing argument" 2)
assert_exit("unknown option" 2 --unknown-option)
assert_exit("missing path" 3 "${WORK_DIR}/does not exist.mp4")
assert_exit("invalid media" 4 "${INVALID_MEDIA}")

message(STATUS "CLI behavior checks passed")
