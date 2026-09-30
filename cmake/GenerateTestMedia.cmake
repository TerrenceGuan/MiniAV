if(NOT DEFINED FFMPEG_EXECUTABLE OR NOT EXISTS "${FFMPEG_EXECUTABLE}")
    message(FATAL_ERROR "ffmpeg executable does not exist: ${FFMPEG_EXECUTABLE}")
endif()

if(NOT DEFINED OUTPUT_DIR)
    message(FATAL_ERROR "OUTPUT_DIR is required")
endif()

if(NOT DEFINED SOURCE_MEDIA OR NOT EXISTS "${SOURCE_MEDIA}")
    message(FATAL_ERROR "SOURCE_MEDIA does not exist: ${SOURCE_MEDIA}")
endif()

file(MAKE_DIRECTORY "${OUTPUT_DIR}")

execute_process(
    COMMAND
    "${FFMPEG_EXECUTABLE}"
    -hide_banner
    -loglevel error
    -y
    -f lavfi
    -i "sine=frequency=440:duration=1"
    -c:a aac
    "${OUTPUT_DIR}/audio-only.m4a"
    RESULT_VARIABLE audio_result
    ERROR_VARIABLE audio_error
    TIMEOUT 20
)

if(NOT audio_result EQUAL 0)
    message(FATAL_ERROR "audio-only generation failed: ${audio_error}")
endif()

execute_process(
    COMMAND
    "${FFMPEG_EXECUTABLE}"
    -hide_banner
    -loglevel error
    -y
    -f lavfi
    -i "testsrc=size=320x180:rate=30:duration=1"
    -c:v mpeg4
    -pix_fmt yuv420p
    "${OUTPUT_DIR}/video-only.mp4"
    RESULT_VARIABLE video_result
    ERROR_VARIABLE video_error
    TIMEOUT 20
)

if(NOT video_result EQUAL 0)
    message(FATAL_ERROR "video-only generation failed: ${video_error}")
endif()

# Keep the MP4 container readable while corrupting compressed H.264 payload.
# This exercises a runtime decoder error instead of merely another open error.
execute_process(
    COMMAND
    "${FFMPEG_EXECUTABLE}"
    -hide_banner
    -loglevel error
    -y
    -i "${SOURCE_MEDIA}"
    -map 0:v:0
    -map 0:a:0
    -c copy
    -bsf:v "noise=amount=-1"
    "${OUTPUT_DIR}/corrupt-payload.mp4"
    RESULT_VARIABLE corrupt_result
    ERROR_VARIABLE corrupt_error
    TIMEOUT 20
)

if(NOT corrupt_result EQUAL 0)
    message(FATAL_ERROR "corrupt media generation failed: ${corrupt_error}")
endif()

message(STATUS "Generated deterministic single-stream and corrupt media fixtures")
