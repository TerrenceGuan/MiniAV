#include "Media/MediaReader.h"
#include "Ffmpeg/FfmpegError.h"
#include "Media/MediaUtils.h"
#include "Common/Logger.h"

#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <unistd.h>
#include <limits.h>
#include <cstdint>
#include <cmath>


MediaReader::MediaReader()
{

}

MediaReader::~MediaReader() = default;

bool MediaReader::open(const std::string& path)
{
    duration_seconds_.reset();  

    AVFormatContext* ctx = nullptr;

    LOG_INFO("MediaReader opening: "+ path);

    // 打开媒体文件并让 FFmpeg 根据输入内容创建格式上下文。
    int result = avformat_open_input( &ctx, path.c_str(), nullptr, nullptr);

    if(result < 0)
    {
        LOG_ERROR("avformat_open_input failed" + ffmpeg_error(result));
        return false;
    }

    format_context_.reset(ctx); //转移所有权，释放旧元素

    // 读取容器中的流信息，例如编码格式、时基、分辨率等元数据。
    result = avformat_find_stream_info( format_context_.get(), nullptr);

    if(result < 0)
    {
        LOG_ERROR("avformat_find_stream_info failed" + ffmpeg_error(result));
        return false;
    }

    const int64_t duration_ts = format_context_->duration;

    if(duration_ts != AV_NOPTS_VALUE && duration_ts >= 0)
    {
        duration_seconds_ = static_cast<double>(duration_ts) / static_cast<double>(AV_TIME_BASE);
    }

    for(unsigned int i = 0; i < format_context_->nb_streams; i++)
    {
        auto stream = format_context_->streams[i];

        if(stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
        {
            if(video_stream_index_ < 0)
            {
                video_stream_index_ = i;

                LOG_INFO("Video stream index="+ std::to_string(i));
            }
        }

        if(stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
        {
            if(audio_stream_index_ < 0)
            {
                audio_stream_index_ = i;

                LOG_INFO("Audio stream index="+ std::to_string(i));
            }
        }
    }

    return true;
}

void MediaReader::read_packets(int count)
{
    AVPacket packet;

    int packet_count = 0;

    while( av_read_frame(format_context_.get(), &packet ) >= 0)
    {
        AVStream* stream = format_context_ ->streams[packet.stream_index];

        AVCodecParameters* codec_parameters = stream->codecpar;

        PacketInfo info{};

        info.stream_index = packet.stream_index;

        info.size = packet.size;

        info.pts = packet.pts;

        info.dts = packet.dts;

        info.pts_time = timestamp_to_seconds(packet.pts,stream->time_base);

        info.dts_time = timestamp_to_seconds(packet.dts, stream->time_base);

        info.type = get_media_type_name(codec_parameters->codec_type);

        info.codec = avcodec_get_name(codec_parameters->codec_id);

        print_packet_info(info);

        av_packet_unref(&packet);

        packet_count++;

        if(packet_count>=count)
            break;
    }
}

int MediaReader::get_video_stream_index() const
{
    return video_stream_index_;
}

AVRational MediaReader::get_video_time_base() const
{
    if(!format_context_ || video_stream_index_ < 0)
    {
        return AVRational{0, 1};
    }

    return format_context_->streams[video_stream_index_]->time_base;
}

AVRational MediaReader::get_audio_time_base() const
{
    if(!format_context_ || audio_stream_index_ < 0)
    {
        return AVRational{0, 1};
    }

    return format_context_->streams[audio_stream_index_]->time_base;
}


int MediaReader::get_audio_stream_index() const
{
    return audio_stream_index_;
}

AVCodecParameters* MediaReader::get_video_codec_parameters()
{
    if(video_stream_index_ < 0)
    {
        return nullptr;
    }

    return format_context_->streams[video_stream_index_]->codecpar;
}

AVCodecParameters* MediaReader::get_audio_codec_parameters()
{
    if(audio_stream_index_ < 0)
    {
        return nullptr;
    }

    return format_context_->streams[audio_stream_index_]->codecpar;
}


DemuxResult MediaReader::process_packets()
{
    while(true)
    {
        const PacketReadResult result = read_one_packet();

        switch(result)
        {
        case PacketReadResult::Packet:
            continue;

        case PacketReadResult::Eof:
            return DemuxResult::Eof;

        case PacketReadResult::Stopped:
            return DemuxResult::Stopped;

        case PacketReadResult::Error:
            return DemuxResult::Error;
        }
    }
}

void MediaReader::set_packet_sink(PacketSink* sink)
{
    packet_sink_ = sink;
}

void MediaReader::request_stop()
{
    stop_requested_ = true;
}

void MediaReader::reset_stop()
{
    stop_requested_ = false;
}

void MediaReader::print_packet_info(const PacketInfo& info)
{
    std::cout << "Packet stream index:"<< info.stream_index<< std::endl;
}

void MediaReader::print_stream_info()
{
}

PacketReadResult MediaReader::read_one_packet()
{
    if(stop_requested_)
    {
        return PacketReadResult::Stopped;
    }

    if(!format_context_)
    {
        LOG_ERROR("MediaReader read_one_packet called before open");
        return PacketReadResult::Error;
    }

    auto packet = make_packet();

    if(!packet)
    {
        LOG_ERROR("av_packet_alloc failed");
        return PacketReadResult::Error;
    }

    const int ret = av_read_frame(format_context_.get(), packet.get());

    if(ret == AVERROR_EOF)
    {
        return PacketReadResult::Eof;
    }

    if(ret < 0)
    {
        LOG_ERROR("av_read_frame failed: " + ffmpeg_error(ret));
        return PacketReadResult::Error;
    }

    if(stop_requested_)
    {
        return PacketReadResult::Stopped;
    }

    if(packet_sink_)
    {
        auto copy = make_packet();

        if(!copy)
        {
            LOG_ERROR("av_packet_alloc copy failed");
            return PacketReadResult::Error;
        }

        const int ref_result = av_packet_ref(copy.get(), packet.get());

        if(ref_result < 0)
        {
            LOG_ERROR(
                "av_packet_ref failed: " +
                ffmpeg_error(ref_result));

            return PacketReadResult::Error;
        }

        packet_sink_->on_packet(std::move(copy));
    }

    return PacketReadResult::Packet;
}

bool MediaReader::seek_seconds(double seconds)
{
    if(!format_context_)
    {
        LOG_ERROR("MediaReader seek called before open");
        return false;
    }

    if(seconds < 0.0)
    {
        LOG_ERROR("MediaReader seek target is negative");
        return false;
    }

    const int64_t target_timestamp = static_cast<int64_t>(seconds * static_cast<double>(AV_TIME_BASE));

    const int ret = avformat_seek_file(
        format_context_.get(),
        -1,
        INT64_MIN,
        target_timestamp,
        INT64_MAX,
        0);

    if(ret < 0)
    {
        LOG_ERROR("avformat_seek_file failed: " + ffmpeg_error(ret));

        return false;
    }

    LOG_INFO("MediaReader seek succeeded: target=" + std::to_string(seconds) + "s");

    return true;
}

std::optional<double> MediaReader::duration_seconds() const
{
    return duration_seconds_;
}


std::optional<double> MediaReader::video_start_seconds() const
{
    if(!format_context_ || video_stream_index_ < 0)
    {
        return std::nullopt;
    }

    const AVStream* stream =
        format_context_->streams[video_stream_index_];

    if(stream->start_time == AV_NOPTS_VALUE ||
       stream->time_base.num <= 0 ||
       stream->time_base.den <= 0)
    {
        return std::nullopt;
    }

    const double seconds =
        timestamp_to_seconds(
            stream->start_time,
            stream->time_base);

    if(!std::isfinite(seconds))
    {
        return std::nullopt;
    }

    return seconds;
}
