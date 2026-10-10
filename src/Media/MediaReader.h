#pragma once
#include "Common/Status.h"
#include "Pipeline/PacketSink.h"
#include <string>
#include "Ffmpeg/FfmpegWrapper.h"
#include <atomic>
#include <optional>

struct PacketInfo
{
    int stream_index;

    int size;

    int64_t pts;
    int64_t dts;

    double pts_time;
    double dts_time;

    std::string type;

    std::string codec;
};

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

    bool open(const std::string& path);

    bool seek_seconds(double seconds);

    void print_stream_info();

    void read_packets(int count);

    void print_packet_info(const PacketInfo& info);

    void set_packet_sink(PacketSink* sink);

    void request_stop();

    void reset_stop();

    std::optional<double> video_start_seconds() const;

    int get_audio_stream_index() const;
    int get_video_stream_index() const;
    std::optional<double> duration_seconds() const;

    AVRational get_video_time_base() const;
    AVRational get_audio_time_base() const;

    AVCodecParameters* get_audio_codec_parameters();
    AVCodecParameters* get_video_codec_parameters();

    DemuxResult process_packets();

    PacketReadResult read_one_packet();

private:
    AVFormatContextPtr format_context_;

    int video_stream_index_ = -1;

    int audio_stream_index_ = -1;

    PacketSink* packet_sink_ = nullptr;

    std::atomic<bool>stop_requested_{false};

    AVRational audio_time_base_{0, 1};

    std::optional<double> duration_seconds_;
    
};
