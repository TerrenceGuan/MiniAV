#pragma once
#include "Common/Status.h"
#include "Media/DataSource/DataSourceAvioBridge.h"
#include <string>
#include "Ffmpeg/FfmpegWrapper.h"
#include <atomic>
#include <optional>

enum class PacketReadResult
{
    Packet,
    Eof,
    Stopped,
    Error
};

class MediaReader
{
public:

    MediaReader();
    ~MediaReader();
    void set_io_interrupt(std::shared_ptr<PlaybackIoInterrupt> interrupt);

    bool open(const std::string& path);

    bool seek_seconds(double seconds);

    void request_stop();

    void reset_stop();
    bool timed_out() const noexcept;
    bool cancelled() const noexcept;
    const std::string& last_error_message() const noexcept;
    int last_av_result() const noexcept;
    int last_raw_av_result() const noexcept;

    std::optional<double> video_start_seconds() const;

    int get_audio_stream_index() const;
    int get_video_stream_index() const;
    std::optional<double> duration_seconds() const;

    AVRational get_video_time_base() const;
    AVRational get_audio_time_base() const;

    AVCodecParameters* get_audio_codec_parameters();
    AVCodecParameters* get_video_codec_parameters();

    PacketReadResult read_one_packet(AVPacketPtr& packet);

private:
    static int reject_external_io(AVFormatContext* context, AVIOContext** stream,
                                  const char* url, int flags,
                                  AVDictionary** options) noexcept;
    bool external_io_rejected_ = false;
    std::shared_ptr<PlaybackIoInterrupt> io_interrupt_;
    std::unique_ptr<DataSourceAvioBridge> avio_bridge_;
    AVFormatContextPtr format_context_;

    int video_stream_index_ = -1;

    int audio_stream_index_ = -1;

    std::atomic<bool>stop_requested_{false};

    AVRational audio_time_base_{0, 1};

    std::optional<double> duration_seconds_;
    std::string last_error_message_;
    int last_av_result_ = 0;
    int last_raw_av_result_ = 0;
    
};
