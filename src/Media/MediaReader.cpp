#include "Media/MediaReader.h"
#include "Ffmpeg/FfmpegError.h"
#include "Media/MediaUtils.h"
#include "Common/Logger.h"

#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <cstdint>
#include <cmath>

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


void MediaReader::request_stop()
{
    stop_requested_ = true;
}

void MediaReader::reset_stop()
{
    stop_requested_ = false;
}

PacketReadResult MediaReader::read_one_packet(AVPacketPtr& packet)
{
    packet.reset();

    if(stop_requested_)
    {
        return PacketReadResult::Stopped;
    }

    if(!format_context_)
    {
        LOG_ERROR("MediaReader read_one_packet called before open");
        return PacketReadResult::Error;
    }

    packet = make_packet();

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
