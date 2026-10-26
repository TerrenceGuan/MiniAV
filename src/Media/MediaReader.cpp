#include "Media/MediaReader.h"
#include "Ffmpeg/FfmpegError.h"
#include "Media/MediaUtils.h"
#include "Media/DataSource/FileDataSource.h"
#include "Media/DataSource/HttpDataSource.h"
#include "Common/Logger.h"

#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <cerrno>
#include <cstdint>
#include <cmath>
#include <memory>
#include <limits>

namespace {
constexpr const char* external_resource_error =
    "Media references external resources; only a single static media file is supported";
struct OperationDeadline {
    explicit OperationDeadline(const std::shared_ptr<PlaybackIoInterrupt>& value)
        : interrupt(value) { interrupt->begin_operation(); }
    ~OperationDeadline() { interrupt->end_operation(); }
    std::shared_ptr<PlaybackIoInterrupt> interrupt;
};
} // namespace

MediaReader::MediaReader()
    : io_interrupt_(std::make_shared<PlaybackIoInterrupt>()) {}

MediaReader::~MediaReader() {
    format_context_.reset();
    avio_bridge_.reset();
}

int MediaReader::reject_external_io(AVFormatContext* context, AVIOContext** stream,
                                     const char*, int, AVDictionary**) noexcept {
    // Custom pb covers the main input only. Nested demuxer I/O must not bypass
    // IDataSource, its budgets, retry rules, or cancellation path.
    if (stream)
        *stream = nullptr;
    if (context && context->opaque)
        static_cast<MediaReader*>(context->opaque)->external_io_rejected_ = true;
    return AVERROR(ENOSYS);
}

void MediaReader::set_io_interrupt(std::shared_ptr<PlaybackIoInterrupt> interrupt) {
    if (interrupt && !format_context_ && !avio_bridge_)
        io_interrupt_ = std::move(interrupt);
}

bool MediaReader::open(const std::string& path)
{
    format_context_.reset();
    avio_bridge_.reset();
    duration_seconds_.reset();
    last_error_message_.clear();
    last_av_result_ = 0;
    last_raw_av_result_ = 0;
    external_io_rejected_ = false;
    video_stream_index_ = -1;
    audio_stream_index_ = -1;
    if (path.empty() || io_interrupt_->interrupted()) {
        if (io_interrupt_->interrupted())
            last_av_result_ = AVERROR_EXIT;
        last_error_message_ = path.empty() ? "Empty media path" : "Open cancelled";
        return false;
    }
    std::shared_ptr<IDataSource> source;
    if (path.rfind("http://", 0) == 0)
        source = std::make_shared<HttpDataSource>();
    else if (path.find("://") == std::string::npos)
        source = std::make_shared<FileDataSource>();
    else {
        last_error_message_ = "Unsupported media URL scheme";
        LOG_ERROR("Unsupported media URL scheme: " + path);
        return false;
    }
    OperationDeadline deadline(io_interrupt_);
    LOG_INFO("MediaReader opening: "+ path);
    avio_bridge_ = std::make_unique<DataSourceAvioBridge>(std::move(source), io_interrupt_);
    if (!avio_bridge_->open(path)) {
        if (io_interrupt_->interrupted())
            last_av_result_ = AVERROR_EXIT;
        last_error_message_ = io_interrupt_->timed_out() ? "Media open timed out" :
            io_interrupt_->interrupted() ? "Media open cancelled" :
            avio_bridge_->diagnostic();
        if (io_interrupt_->interrupted() && !io_interrupt_->timed_out())
            LOG_INFO(last_error_message_);
        else
            LOG_ERROR("Data source open failed: " + last_error_message_);
        avio_bridge_.reset();
        return false;
    }
    AVFormatContext* ctx = avformat_alloc_context();
    if (!ctx) {
        last_error_message_ = "avformat_alloc_context failed";
        LOG_ERROR("avformat_alloc_context failed");
        avio_bridge_.reset();
        return false;
    }
    ctx->pb = avio_bridge_->context();
    ctx->flags |= AVFMT_FLAG_CUSTOM_IO;
    ctx->opaque = this;
    ctx->io_open = &MediaReader::reject_external_io;
    ctx->interrupt_callback.callback = &DataSourceAvioBridge::interrupt_callback;
    ctx->interrupt_callback.opaque = io_interrupt_.get();
    int result = avformat_open_input(&ctx, nullptr, nullptr, nullptr);
    last_raw_av_result_ = result;
    last_av_result_ = io_interrupt_->interrupted() ? AVERROR_EXIT :
        external_io_rejected_ ? AVERROR(ENOSYS) : result;
    format_context_.reset(ctx);
    if (result < 0 || external_io_rejected_) {
        last_error_message_ = io_interrupt_->timed_out() ? "Media open timed out" :
            io_interrupt_->interrupted() ? "Media open cancelled" :
            external_io_rejected_ ? external_resource_error :
            "avformat_open_input: " + ffmpeg_error(result) + "; " +
                avio_bridge_->diagnostic();
        if (cancelled())
            LOG_INFO(last_error_message_);
        else
            LOG_ERROR(last_error_message_);
        format_context_.reset();
        avio_bridge_.reset();
        return false;
    }
    result = avformat_find_stream_info( format_context_.get(), nullptr);
    last_raw_av_result_ = result;
    last_av_result_ = io_interrupt_->interrupted() ? AVERROR_EXIT :
        external_io_rejected_ ? AVERROR(ENOSYS) : result;

    if(result < 0 || external_io_rejected_)
    {
        last_error_message_ = io_interrupt_->timed_out() ? "Media open timed out" :
            io_interrupt_->interrupted() ? "Media open cancelled" :
            external_io_rejected_ ? external_resource_error :
            "avformat_find_stream_info: " + ffmpeg_error(result) + "; " +
                avio_bridge_->diagnostic();
        if (cancelled())
            LOG_INFO(last_error_message_);
        else
            LOG_ERROR(last_error_message_);
        format_context_.reset();
        avio_bridge_.reset();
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

    if (io_interrupt_->interrupted()) {
        last_av_result_ = AVERROR_EXIT;
        last_error_message_ = io_interrupt_->timed_out() ?
            "Media open timed out" : "Media open cancelled";
        format_context_.reset();
        avio_bridge_.reset();
        return false;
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
    io_interrupt_->request_stop();
}

void MediaReader::reset_stop()
{
    stop_requested_ = false;
    if (!format_context_ && !avio_bridge_ && io_interrupt_->interrupted())
        io_interrupt_ = std::make_shared<PlaybackIoInterrupt>();
}

bool MediaReader::timed_out() const noexcept { return io_interrupt_->timed_out(); }
bool MediaReader::cancelled() const noexcept {
    return io_interrupt_->interrupted() && !io_interrupt_->timed_out();
}
const std::string& MediaReader::last_error_message() const noexcept {
    return last_error_message_;
}
int MediaReader::last_av_result() const noexcept { return last_av_result_; }
int MediaReader::last_raw_av_result() const noexcept { return last_raw_av_result_; }

PacketReadResult MediaReader::read_one_packet(AVPacketPtr& packet)
{
    packet.reset();

    if(stop_requested_)
    {
        last_av_result_ = AVERROR_EXIT;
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

    OperationDeadline deadline(io_interrupt_);
    const int ret = av_read_frame(format_context_.get(), packet.get());
    last_raw_av_result_ = ret;
    last_av_result_ = io_interrupt_->interrupted() ? AVERROR_EXIT : ret;

    if (io_interrupt_->interrupted() || ret == AVERROR_EXIT) {
        if (io_interrupt_->timed_out())
            last_error_message_ = "Media read timed out";
        return io_interrupt_->timed_out() ? PacketReadResult::Error
                                          : PacketReadResult::Stopped;
    }

    if (external_io_rejected_) {
        last_av_result_ = AVERROR(ENOSYS);
        last_error_message_ = external_resource_error;
        return PacketReadResult::Error;
    }

    if(ret == AVERROR_EOF)
    {
        return PacketReadResult::Eof;
    }

    if(ret < 0)
    {
        last_error_message_ = io_interrupt_->timed_out() ? "Media read timed out" :
            "av_read_frame: " + ffmpeg_error(ret) + "; " +
                (avio_bridge_ ? avio_bridge_->diagnostic() : "no source");
        LOG_ERROR(last_error_message_);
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

    const long double scaled = static_cast<long double>(seconds) * AV_TIME_BASE;
    if(!std::isfinite(seconds) || seconds < 0.0 ||
       scaled > static_cast<long double>(std::numeric_limits<std::int64_t>::max()))
    {
        LOG_ERROR("MediaReader seek target is invalid");
        return false;
    }

    const int64_t target_timestamp = static_cast<int64_t>(scaled);

    OperationDeadline deadline(io_interrupt_);
    const int ret = avformat_seek_file(
        format_context_.get(),
        -1,
        INT64_MIN,
        target_timestamp,
        INT64_MAX,
        0);
    last_raw_av_result_ = ret;
    last_av_result_ = io_interrupt_->interrupted() ? AVERROR_EXIT : ret;

    if (io_interrupt_->interrupted()) {
        last_error_message_ = io_interrupt_->timed_out() ?
            "Media seek timed out" : "Media seek cancelled";
        if (io_interrupt_->timed_out())
            LOG_ERROR(last_error_message_);
        return false;
    }

    if (external_io_rejected_) {
        last_av_result_ = AVERROR(ENOSYS);
        last_error_message_ = external_resource_error;
        return false;
    }

    if(ret < 0)
    {
        last_error_message_ = "avformat_seek_file: " + ffmpeg_error(ret) + "; " +
            (avio_bridge_ ? avio_bridge_->diagnostic() : "no source");
        LOG_ERROR(last_error_message_);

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
