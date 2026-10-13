cmake_minimum_required(VERSION 3.22)

project(MiniAV VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(MINIAV_ENABLE_ASAN "Enable AddressSanitizer with GCC/Clang" OFF)
option(MINIAV_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer with GCC/Clang" OFF)

include(cmake/MiniAVSanitizers.cmake)
miniav_configure_sanitizers(miniav_sanitizers)

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)

pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale libswresample)
pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)

# Some Windows pkg-config installations spell the compiler's implicit include
# root as "bin/../include". Re-adding that directory with -isystem breaks
# libstdc++ headers that use include_next (for example <cstdlib>). Keep the
# imported target portable by dropping only paths the active compiler already
# searches implicitly.
function(miniav_filter_implicit_include_directories output_variable)
    set(miniav_filtered_include_directories)

    foreach(miniav_include_directory IN LISTS ARGN)
        set(miniav_normalized_include "${miniav_include_directory}")
        cmake_path(
            NORMAL_PATH
            miniav_normalized_include
            OUTPUT_VARIABLE miniav_normalized_include
        )
        if(WIN32)
            string(TOLOWER "${miniav_normalized_include}" miniav_normalized_include)
        endif()

        set(miniav_is_implicit FALSE)

        foreach(miniav_implicit_directory IN LISTS CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES)
            set(miniav_normalized_implicit "${miniav_implicit_directory}")
            cmake_path(
                NORMAL_PATH
                miniav_normalized_implicit
                OUTPUT_VARIABLE miniav_normalized_implicit
            )
            if(WIN32)
                string(TOLOWER "${miniav_normalized_implicit}" miniav_normalized_implicit)
            endif()

            if(miniav_normalized_include STREQUAL miniav_normalized_implicit)
                set(miniav_is_implicit TRUE)
                break()
            endif()
        endforeach()

        if(NOT miniav_is_implicit)
            list(APPEND
                miniav_filtered_include_directories
                "${miniav_include_directory}"
            )
        endif()
    endforeach()

    set(
        ${output_variable}
        "${miniav_filtered_include_directories}"
        PARENT_SCOPE
    )
endfunction()

function(miniav_remove_implicit_include_directories target_name)
    get_target_property(
        miniav_target_include_directories
        ${target_name}
        INTERFACE_INCLUDE_DIRECTORIES
    )

    if(NOT miniav_target_include_directories)
        return()
    endif()

    miniav_filter_implicit_include_directories(
        miniav_filtered_include_directories
        ${miniav_target_include_directories}
    )

    set_target_properties(
        ${target_name}
        PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${miniav_filtered_include_directories}"
    )
endfunction()

miniav_remove_implicit_include_directories(PkgConfig::FFMPEG)
miniav_remove_implicit_include_directories(PkgConfig::SDL2)
miniav_filter_implicit_include_directories(
    MINIAV_SDL2_INCLUDE_DIRS
    ${SDL2_INCLUDE_DIRS}
)

function(miniav_enable_warnings target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W4)
    else()
        target_compile_options(
            ${target_name}
            PRIVATE
            -Wall
            -Wextra
            -Wpedantic
        )
    endif()
endfunction()

include(FetchContent)

FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG v1.92.9b
    GIT_SHALLOW TRUE
)

FetchContent_MakeAvailable(imgui)

add_library(
    miniav_imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp

    ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl2.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_sdlrenderer2.cpp
)

target_include_directories(
    miniav_imgui
    PUBLIC
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends
    PRIVATE
    ${MINIAV_SDL2_INCLUDE_DIRS}
)



if(WIN32)
    target_link_directories(miniav_imgui PUBLIC ${SDL2_LIBRARY_DIRS})
    target_link_libraries(miniav_imgui PUBLIC SDL2 miniav_sanitizers)
else()
    target_link_libraries(miniav_imgui PUBLIC PkgConfig::SDL2 miniav_sanitizers)
endif()

miniav_enable_warnings(miniav_imgui)

set(
    MINIAV_CORE_SOURCES
    src/Audio/DummyAudioOutput.cpp
    src/Audio/SdlAudioOutput.cpp
    src/Common/Logger.cpp
    src/Common/WindowsUtf8.cpp
    src/Clock/PlaybackClock.cpp
    src/Decoder/AudioDecoder.cpp
    src/Decoder/AudioResampler.cpp
    src/Decoder/VideoDecoder.cpp
    src/Ffmpeg/FfmpegError.cpp
    src/Media/MediaReader.cpp
    src/Media/MediaUtils.cpp
    src/Pipeline/MediaPipeline.cpp
    src/Pipeline/MediaPipelineControl.cpp
    src/Pipeline/MediaPipelineDiagnostics.cpp
    src/Pipeline/MediaPipelineWorkers.cpp
    src/Pipeline/PacketDispatcher.cpp
    src/Player/PlayerController.cpp
    src/Player/AsyncPlayerController.cpp
    src/Queue/AudioQueue.cpp
    src/Queue/FrameQueue.cpp
    src/Queue/PacketQueue.cpp
    src/Sync/VideoSync.cpp
    src/Video/SdlVideoOutput.cpp
)

# Production code is compiled once and shared by the CLI and all tests. Keeping
# it in one target also prevents tests from silently using a different source
# list than the executable.
add_library(miniav_core STATIC ${MINIAV_CORE_SOURCES})

target_include_directories(
    miniav_core
    PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    PRIVATE
    ${MINIAV_SDL2_INCLUDE_DIRS}
)

target_link_libraries(
    miniav_core
    PUBLIC
    PkgConfig::FFMPEG
    Threads::Threads
    miniav_sanitizers
)

if(WIN32)
    target_link_directories(miniav_core PUBLIC ${SDL2_LIBRARY_DIRS})
    target_link_libraries(miniav_core PUBLIC SDL2)
else()
    target_link_libraries(miniav_core PUBLIC PkgConfig::SDL2)
endif()

miniav_enable_warnings(miniav_core)

add_executable(miniav_probe src/App/Main.cpp)
target_link_libraries(miniav_probe PRIVATE miniav_core)
target_compile_definitions(
    miniav_probe
    PRIVATE
    MINIAV_VERSION="${PROJECT_VERSION}"
)
miniav_enable_warnings(miniav_probe)


add_executable(
    miniav_gui_prototype
    src/App/GuiPrototype.cpp
)

set_target_properties(
    miniav_gui_prototype
    PROPERTIES
    OUTPUT_NAME MiniAV
)

target_link_libraries(
    miniav_gui_prototype
    PRIVATE
    miniav_imgui
    miniav_core
)

if(WIN32)
    target_link_libraries(
        miniav_gui_prototype
        PRIVATE comdlg32 shell32
    )
endif()



target_compile_definitions(
    miniav_gui_prototype
    PRIVATE
    SDL_MAIN_HANDLED
)

miniav_enable_warnings(miniav_gui_prototype)


include(CTest)

if(BUILD_TESTING)
    get_filename_component(
        MINIAV_RUNTIME_BIN_DIR
        "${PKG_CONFIG_EXECUTABLE}"
        DIRECTORY
    )

    function(miniav_configure_test_runtime test_name)
        if(WIN32)
            set_tests_properties(
                ${test_name}
                PROPERTIES
                ENVIRONMENT_MODIFICATION
                "PATH=path_list_prepend:${MINIAV_RUNTIME_BIN_DIR}"
            )
        endif()
    endfunction()

    function(miniav_register_test test_name target_name label timeout_seconds)
        add_test(NAME ${test_name} COMMAND ${target_name})
        set_tests_properties(
            ${test_name}
            PROPERTIES
            LABELS "${label}"
            TIMEOUT ${timeout_seconds}
        )
        miniav_configure_test_runtime(${test_name})
    endfunction()

    add_executable(
        packet_backpressure_test
        src/Tests/PacketBackpressureTest.cpp
    )
    target_link_libraries(packet_backpressure_test PRIVATE miniav_core)
    miniav_enable_warnings(packet_backpressure_test)
    miniav_register_test(packet_backpressure packet_backpressure_test unit 10)

    add_executable(queue_contract_test src/Tests/QueueContractTest.cpp)
    target_link_libraries(queue_contract_test PRIVATE miniav_core)
    miniav_enable_warnings(queue_contract_test)
    miniav_register_test(queue_contract queue_contract_test unit 10)

    add_executable(player_state_test src/Tests/PlayerStateTest.cpp)
    target_link_libraries(player_state_test PRIVATE miniav_core)
    miniav_enable_warnings(player_state_test)
    miniav_register_test(player_state player_state_test integration 30)
    set_tests_properties(
        player_state
        PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    )

    add_executable(
        player_controller_test
        src/Tests/PlayerControllerTest.cpp
    )

    target_link_libraries(
        player_controller_test
        PRIVATE miniav_core
    )

    miniav_enable_warnings(player_controller_test)

    miniav_register_test(
        player_controller
        player_controller_test
        integration
        30
    )

    set_tests_properties(
        player_controller
        PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    )

    add_executable(
        async_player_controller_test    
        src/Tests/AsyncPlayerControllerTest.cpp
    )

    target_link_libraries(
        async_player_controller_test
        PRIVATE miniav_core
    )

    miniav_enable_warnings(async_player_controller_test)

    miniav_register_test(
        async_player_controller
        async_player_controller_test
        integration
        30
    )

    set_tests_properties(
        async_player_controller
        PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    )



    add_executable(playback_clock_test src/Tests/PlaybackClockTest.cpp)
    target_link_libraries(playback_clock_test PRIVATE miniav_core)
    miniav_enable_warnings(playback_clock_test)
    miniav_register_test(playback_clock playback_clock_test unit 10)

    add_executable(video_sync_test src/Tests/VideoSyncTest.cpp)
    target_link_libraries(video_sync_test PRIVATE miniav_core)
    miniav_enable_warnings(video_sync_test)
    miniav_register_test(video_sync video_sync_test unit 10)

    add_executable(logger_test src/Tests/LoggerTest.cpp)
    target_link_libraries(logger_test PRIVATE miniav_core)
    miniav_enable_warnings(logger_test)
    miniav_register_test(logger logger_test unit 10)

    find_program(
        MINIAV_FFMPEG_EXECUTABLE
        NAMES ffmpeg
        HINTS "${MINIAV_RUNTIME_BIN_DIR}"
        REQUIRED
    )

    set(MINIAV_GENERATED_MEDIA_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated-media")

    add_test(
        NAME generate_test_media
        COMMAND
        ${CMAKE_COMMAND}
        "-DFFMPEG_EXECUTABLE=${MINIAV_FFMPEG_EXECUTABLE}"
        "-DOUTPUT_DIR=${MINIAV_GENERATED_MEDIA_DIR}"
        "-DSOURCE_MEDIA=${CMAKE_CURRENT_SOURCE_DIR}/samples/BeatTest.mp4"
        -P
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateTestMedia.cmake"
    )
    set_tests_properties(
        generate_test_media
        PROPERTIES
        FIXTURES_SETUP generated_media
        LABELS "fixture"
        TIMEOUT 30
    )

    add_executable(
        single_stream_test
        src/Tests/SingleStreamTest.cpp
    )
    target_link_libraries(single_stream_test PRIVATE miniav_core)
    miniav_enable_warnings(single_stream_test)
    add_test(
        NAME single_stream_playback
        COMMAND
        single_stream_test
        "${MINIAV_GENERATED_MEDIA_DIR}/audio-only.m4a"
        "${MINIAV_GENERATED_MEDIA_DIR}/video-only.mp4"
    )
    set_tests_properties(
        single_stream_playback
        PROPERTIES
        FIXTURES_REQUIRED generated_media
        LABELS "integration"
        TIMEOUT 30
    )
    miniav_configure_test_runtime(single_stream_playback)

    add_executable(
        corrupt_media_test
        src/Tests/CorruptMediaTest.cpp
    )
    target_link_libraries(corrupt_media_test PRIVATE miniav_core)
    miniav_enable_warnings(corrupt_media_test)
    add_test(
        NAME corrupt_media_error
        COMMAND
        corrupt_media_test
        "${MINIAV_GENERATED_MEDIA_DIR}/corrupt-payload.mp4"
    )
    set_tests_properties(
        corrupt_media_error
        PROPERTIES
        FIXTURES_REQUIRED generated_media
        LABELS "integration"
        TIMEOUT 30
    )
    miniav_configure_test_runtime(corrupt_media_error)

    add_executable(
        integration_regression_test
        src/Tests/IntegrationRegressionTest.cpp
    )
    target_link_libraries(integration_regression_test PRIVATE miniav_core)
    miniav_enable_warnings(integration_regression_test)
    miniav_register_test(
        integration_regression
        integration_regression_test
        integration
        120
    )
    set_tests_properties(
        integration_regression
        PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    )

    # These tests construct the real SDL audio/video outputs.  Keep them from
    # competing for the same process-external devices during parallel CTest
    # runs; the pure headless tests remain fully parallel.
    set_tests_properties(
        player_state
        player_controller
        async_player_controller
        integration_regression
        PROPERTIES
        RESOURCE_LOCK miniav_sdl_io
    )

    add_executable(
        miniav_stability
        src/Tests/StabilityRunner.cpp
    )
    target_link_libraries(miniav_stability PRIVATE miniav_core)
    miniav_enable_warnings(miniav_stability)

    add_test(
        NAME cli_behavior
        COMMAND
        ${CMAKE_COMMAND}
        "-DPROGRAM=$<TARGET_FILE:miniav_probe>"
        "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/cli-test"
        "-DEXPECTED_VERSION=${PROJECT_VERSION}"
        -P
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CliBehaviorTest.cmake"
    )
    set_tests_properties(
        cli_behavior
        PROPERTIES
        LABELS "cli"
        TIMEOUT 30
    )

    miniav_configure_test_runtime(cli_behavior)

    add_executable(
        video_frame_mailbox_test
        src/Tests/VideoFrameMailboxTest.cpp
    )

    target_link_libraries(
        video_frame_mailbox_test
        PRIVATE
        miniav_core
    )

    miniav_enable_warnings(video_frame_mailbox_test)

    miniav_register_test(
        video_frame_mailbox
        video_frame_mailbox_test
        unit
        10
    )

    add_executable(
        gui_video_output_test
        src/Tests/GuiVideoOutputTest.cpp
    )

    target_link_libraries(
        gui_video_output_test
        PRIVATE miniav_core
    )

    miniav_enable_warnings(gui_video_output_test)

    miniav_register_test(
        gui_video_output
        gui_video_output_test
        unit
        10
)


    add_executable(
        pcm_gain_test
        src/Tests/PcmGainTest.cpp
    )

    target_link_libraries(
        pcm_gain_test
        PRIVATE miniav_core
    )

    miniav_enable_warnings(pcm_gain_test)

    miniav_register_test(
        pcm_gain
        pcm_gain_test
        unit
        10
    )

    add_executable(
        windows_utf8_test
        src/Tests/WindowsUtf8Test.cpp
    )

    target_link_libraries(
        windows_utf8_test
        PRIVATE miniav_core
    )

    miniav_enable_warnings(windows_utf8_test)

    miniav_register_test(
        windows_utf8
        windows_utf8_test
        unit
        10
    )

    add_executable(
        r5_concurrency_test
        src/Tests/R5ConcurrencyTest.cpp
    )

    target_link_libraries(
        r5_concurrency_test
        PRIVATE miniav_core
    )

    miniav_enable_warnings(r5_concurrency_test)

    add_test(
        NAME r5_concurrency
        COMMAND
        r5_concurrency_test
        "${CMAKE_CURRENT_SOURCE_DIR}/samples/BeatTest.mp4"
        "${MINIAV_GENERATED_MEDIA_DIR}/audio-only.m4a"
        "${MINIAV_GENERATED_MEDIA_DIR}/corrupt-payload.mp4"
    )

    set_tests_properties(
        r5_concurrency
        PROPERTIES
        FIXTURES_REQUIRED generated_media
        LABELS "integration;r5"
        TIMEOUT 120
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    )

    miniav_configure_test_runtime(r5_concurrency)

endif()
