cmake_minimum_required(VERSION 3.22)

project(MiniAV VERSION 0.1.0 LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "MiniAV supports Windows only (MSYS2 UCRT64).")
endif()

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
# libstdc++ headers that use include_next (for example <cstdlib>). Drop paths
# the active compiler already searches implicitly.
function(miniav_filter_implicit_include_directories output_variable)
    set(miniav_filtered_include_directories)

    foreach(miniav_include_directory IN LISTS ARGN)
        set(miniav_normalized_include "${miniav_include_directory}")
        cmake_path(
            NORMAL_PATH
            miniav_normalized_include
            OUTPUT_VARIABLE miniav_normalized_include
        )
        string(TOLOWER "${miniav_normalized_include}" miniav_normalized_include)

        set(miniav_is_implicit FALSE)

        foreach(miniav_implicit_directory IN LISTS CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES)
            set(miniav_normalized_implicit "${miniav_implicit_directory}")
            cmake_path(
                NORMAL_PATH
                miniav_normalized_implicit
                OUTPUT_VARIABLE miniav_normalized_implicit
            )
            string(TOLOWER "${miniav_normalized_implicit}" miniav_normalized_implicit)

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



target_link_directories(miniav_imgui PUBLIC ${SDL2_LIBRARY_DIRS})
target_link_libraries(miniav_imgui PUBLIC SDL2 miniav_sanitizers)

miniav_enable_warnings(miniav_imgui)

set(
    MINIAV_CORE_SOURCES
    src/Audio/SdlAudioOutput.cpp
    src/Common/Logger.cpp
    src/Common/WindowsUtf8.cpp
    src/Clock/PlaybackClock.cpp
    src/Decoder/AudioResampler.cpp
    src/Decoder/FfmpegDecoder.cpp
    src/Ffmpeg/FfmpegError.cpp
    src/Media/DataSource/FileDataSource.cpp
    src/Media/DataSource/DataSourceAvioBridge.cpp
    src/Media/DataSource/PlaybackIoInterrupt.cpp
    src/Media/DataSource/ByteRingBuffer.cpp
    src/Media/DataSource/ChunkIndex.cpp
    src/Media/DataSource/HttpChunkScheduler.cpp
    src/Media/DataSource/HttpDataSource.cpp
    src/Media/Http/HttpRangeClient.cpp
    src/Media/Http/HttpUrl.cpp
    src/Media/Http/WinHttpRangeBackend.cpp
    src/Media/MediaReader.cpp
    src/Media/MediaUtils.cpp
    src/Pipeline/MediaPipeline.cpp
    src/Pipeline/MediaPipelineControl.cpp
    src/Pipeline/MediaPipelineDiagnostics.cpp
    src/Pipeline/MediaPipelineWorkers.cpp
    src/Pipeline/PacketDispatcher.cpp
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

target_link_directories(miniav_core PUBLIC ${SDL2_LIBRARY_DIRS})
target_link_libraries(miniav_core PUBLIC SDL2)
target_link_libraries(miniav_core PRIVATE winhttp)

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

target_link_libraries(
    miniav_gui_prototype
    PRIVATE comdlg32 shell32
)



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
    set(
        MINIAV_TEST_FFMPEG_BIN_DIR
        ""
        CACHE PATH
        "Optional FFmpeg DLL directory prepended to PATH for CTest"
    )

    function(miniav_configure_test_runtime test_name)
        set(
            miniav_test_environment_modifications
            "PATH=path_list_prepend:${MINIAV_RUNTIME_BIN_DIR}"
        )

        if(MINIAV_TEST_FFMPEG_BIN_DIR)
            list(
                APPEND
                miniav_test_environment_modifications
                "PATH=path_list_prepend:${MINIAV_TEST_FFMPEG_BIN_DIR}"
            )
        endif()

        set_tests_properties(
            ${test_name}
            PROPERTIES
            ENVIRONMENT_MODIFICATION
            "${miniav_test_environment_modifications}"
        )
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

    function(miniav_add_test_target target_name source_file)
        add_executable(${target_name} ${source_file})
        target_link_libraries(${target_name} PRIVATE miniav_core)
        miniav_enable_warnings(${target_name})
    endfunction()

    function(miniav_add_test test_name target_name source_file label timeout_seconds)
        miniav_add_test_target(${target_name} ${source_file})
        miniav_register_test(
            ${test_name}
            ${target_name}
            ${label}
            ${timeout_seconds}
        )
    endfunction()

    miniav_add_test(
        packet_backpressure
        packet_backpressure_test
        src/Tests/PacketBackpressureTest.cpp
        unit
        10
    )

    miniav_add_test(
        queue_contract
        queue_contract_test
        src/Tests/QueueContractTest.cpp
        unit
        10
    )

    miniav_add_test(
        data_source
        data_source_test
        src/Tests/DataSourceTest.cpp
        unit
        10
    )

    miniav_add_test(
        byte_ring_buffer
        byte_ring_buffer_test
        src/Tests/ByteRingBufferTest.cpp
        unit
        30
    )

    miniav_add_test(chunk_index chunk_index_test src/Tests/ChunkIndexTest.cpp unit 10)
    miniav_add_test(http_chunk_scheduler http_chunk_scheduler_test
                    src/Tests/HttpChunkSchedulerTest.cpp unit 30)
    miniav_add_test(http_seek http_seek_test src/Tests/HttpSeekTest.cpp unit 30)
    add_executable(http_seek_loopback_test src/Tests/HttpSeekLoopbackTest.cpp
                   src/Tests/Support/LoopbackHttpServer.cpp)
    target_link_libraries(http_seek_loopback_test PRIVATE miniav_core ws2_32)
    miniav_enable_warnings(http_seek_loopback_test)
    miniav_register_test(http_seek_loopback http_seek_loopback_test unit 30)
    add_executable(avio_http_media_test src/Tests/AvioHttpMediaTest.cpp
                   src/Tests/Support/LoopbackHttpServer.cpp)
    target_link_libraries(avio_http_media_test PRIVATE miniav_core ws2_32 psapi)
    miniav_enable_warnings(avio_http_media_test)
    add_test(NAME avio_http_media COMMAND avio_http_media_test
             "${CMAKE_CURRENT_BINARY_DIR}/generated-media/video-only-10s.mp4"
             "${CMAKE_CURRENT_BINARY_DIR}/generated-media/video-only-10s-tail.mp4")
    set_tests_properties(avio_http_media PROPERTIES FIXTURES_REQUIRED generated_media
                         LABELS "integration" TIMEOUT 60)
    miniav_configure_test_runtime(avio_http_media)
    add_executable(stage08_long_playback_test EXCLUDE_FROM_ALL src/Tests/Stage08LongPlayback.cpp
                   src/Tests/Support/LoopbackHttpServer.cpp)
    target_link_libraries(stage08_long_playback_test PRIVATE miniav_core ws2_32)
    miniav_enable_warnings(stage08_long_playback_test)
      miniav_add_test(http_retry http_retry_test src/Tests/HttpRetryTest.cpp unit 30)
      add_executable(http_retry_loopback_test src/Tests/HttpRetryLoopbackTest.cpp
                     src/Tests/Support/LoopbackHttpServer.cpp)
      target_link_libraries(http_retry_loopback_test PRIVATE miniav_core ws2_32)
      miniav_enable_warnings(http_retry_loopback_test)
      miniav_register_test(http_retry_loopback http_retry_loopback_test unit 120)

    add_executable(http_data_source_test src/Tests/HttpDataSourceTest.cpp
                   src/Tests/Support/LoopbackHttpServer.cpp)
    target_link_libraries(http_data_source_test PRIVATE miniav_core ws2_32)
    miniav_enable_warnings(http_data_source_test)
    miniav_register_test(http_data_source http_data_source_test unit 30)

    add_executable(
        http_range_test
        src/Tests/HttpRangeClientTest.cpp
        src/Tests/Support/LoopbackHttpServer.cpp
    )
    target_link_libraries(http_range_test PRIVATE miniav_core ws2_32)
    miniav_enable_warnings(http_range_test)
    miniav_register_test(http_range http_range_test unit 20)

    add_executable(
        http_cancellation_test
        src/Tests/HttpCancellationTest.cpp
        src/Tests/Support/LoopbackHttpServer.cpp
    )
    target_link_libraries(http_cancellation_test PRIVATE miniav_core ws2_32 iphlpapi psapi)
    miniav_enable_warnings(http_cancellation_test)
    miniav_register_test(http_cancellation http_cancellation_test unit 300)

    miniav_add_test(
        player_state
        player_state_test
        src/Tests/PlayerStateTest.cpp
        integration
        30
    )
    set_tests_properties(
        player_state
        PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    )

    miniav_add_test(
        player_session
        player_session_test
        src/Tests/PlayerSessionTest.cpp
        integration
        30
    )

    set_tests_properties(
        player_session
        PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    )

    miniav_add_test(
        async_player_controller
        async_player_controller_test
        src/Tests/AsyncPlayerControllerTest.cpp
        integration
        30
    )

    set_tests_properties(
        async_player_controller
        PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    )



    miniav_add_test(
        playback_clock playback_clock_test
        src/Tests/PlaybackClockTest.cpp unit 10
    )
    miniav_add_test(
        video_sync video_sync_test
        src/Tests/VideoSyncTest.cpp unit 10
    )
    miniav_add_test(
        logger logger_test
        src/Tests/LoggerTest.cpp unit 10
    )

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

    miniav_add_test_target(
        single_stream_test
        src/Tests/SingleStreamTest.cpp
    )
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

    miniav_add_test_target(
        corrupt_media_test
        src/Tests/CorruptMediaTest.cpp
    )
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

    miniav_add_test(
        integration_regression
        integration_regression_test
        src/Tests/IntegrationRegressionTest.cpp
        integration
        120
    )
    set_tests_properties(
        integration_regression
        PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    )

    # The integration regression deliberately exercises the real SDL
    # audio/video outputs. The state and controller suites inject headless
    # outputs and can run in parallel without process-external devices.
    set_tests_properties(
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

    miniav_add_test(
        video_frame_mailbox
        video_frame_mailbox_test
        src/Tests/VideoFrameMailboxTest.cpp
        unit
        10
    )

    miniav_add_test(
        gui_video_output
        gui_video_output_test
        src/Tests/GuiVideoOutputTest.cpp
        unit
        10
    )

    miniav_add_test(
        pcm_gain
        pcm_gain_test
        src/Tests/PcmGainTest.cpp
        unit
        10
    )

    miniav_add_test(
        sdl_audio_clock
        sdl_audio_clock_test
        src/Tests/SdlAudioClockTest.cpp
        integration
        15
    )
    set_tests_properties(
        sdl_audio_clock
        PROPERTIES
        ENVIRONMENT "SDL_AUDIODRIVER=dummy"
        RESOURCE_LOCK miniav_sdl_io
    )

    miniav_add_test(
        windows_utf8
        windows_utf8_test
        src/Tests/WindowsUtf8Test.cpp
        unit
        10
    )

    miniav_add_test_target(
        r5_concurrency_test
        src/Tests/R5ConcurrencyTest.cpp
    )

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
