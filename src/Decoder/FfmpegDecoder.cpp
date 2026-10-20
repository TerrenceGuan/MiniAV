#include "Decoder/FfmpegDecoder.h"

#include "Common/Logger.h"

#include <utility>

FfmpegDecoder::FfmpegDecoder(std::string name)
    : name_(std::move(name))
{
}

DecoderStatus FfmpegDecoder::open(const AVCodecParameters* codec_parameters)
{
    if(!codec_parameters)
    {
        return DecoderStatus::InvalidParameters;
    }

    const AVCodec* codec = avcodec_find_decoder(codec_parameters->codec_id);

    if(!codec)
    {
        return DecoderStatus::DecoderNotFound;
    }

    codec_context_ = make_codec_context(codec);

    if(!codec_context_)
    {
        return DecoderStatus::ContextAllocFailed;
    }

    if(avcodec_parameters_to_context(codec_context_.get(), codec_parameters) < 0)
    {
        return DecoderStatus::ParametersCopyFailed;
    }

    if(avcodec_open2(codec_context_.get(), codec, nullptr) < 0)
    {
        LOG_ERROR(name_ + " open codec failed");
        return DecoderStatus::DecoderOpenFailed;
    }

    LOG_INFO(name_ + " initialized");
    return DecoderStatus::Ok;
}

DecodeResult FfmpegDecoder::decode(
    const AVPacket& packet,
    FrameCallback callback)
{
    if(!codec_context_)
    {
        LOG_ERROR(name_ + " decode called before open");
        return DecodeResult::Error;
    }

    auto frame = make_frame();

    if(!frame)
    {
        LOG_ERROR(name_ + " frame allocation failed");
        return DecodeResult::Error;
    }

    int result = avcodec_send_packet(codec_context_.get(), &packet);

    if(result < 0)
    {
        LOG_ERROR(name_ + " send packet failed");
        return DecodeResult::Error;
    }

    bool got_frame = false;

    while((result = avcodec_receive_frame(codec_context_.get(), frame.get())) == 0)
    {
        got_frame = true;

        if(callback)
        {
            AVFramePtr output_frame(av_frame_clone(frame.get()));

            if(!output_frame)
            {
                LOG_ERROR(name_ + " frame clone failed");
                return DecodeResult::Error;
            }

            callback(std::move(output_frame));
        }

        av_frame_unref(frame.get());
    }

    if(result == AVERROR(EAGAIN))
    {
        return got_frame ? DecodeResult::FrameReady : DecodeResult::NeedMorePacket;
    }

    if(result < 0)
    {
        LOG_ERROR(name_ + " receive frame failed");
        return DecodeResult::Error;
    }

    return got_frame ? DecodeResult::FrameReady : DecodeResult::Error;
}

bool FfmpegDecoder::flush(FrameCallback callback)
{
    if(!codec_context_)
    {
        LOG_ERROR(name_ + " flush called before open");
        return false;
    }

    int result = avcodec_send_packet(codec_context_.get(), nullptr);

    if(result < 0 && result != AVERROR_EOF)
    {
        LOG_ERROR(name_ + " flush send packet failed");
        return false;
    }

    auto frame = make_frame();

    if(!frame)
    {
        LOG_ERROR(name_ + " flush frame allocation failed");
        return false;
    }

    while(true)
    {
        result = avcodec_receive_frame(codec_context_.get(), frame.get());

        if(result == 0)
        {
            if(callback)
            {
                AVFramePtr output_frame(av_frame_clone(frame.get()));

                if(!output_frame)
                {
                    LOG_ERROR(name_ + " flush frame clone failed");
                    return false;
                }

                callback(std::move(output_frame));
            }

            av_frame_unref(frame.get());
            continue;
        }

        if(result == AVERROR_EOF || result == AVERROR(EAGAIN))
        {
            return true;
        }

        LOG_ERROR(name_ + " flush receive frame failed");
        return false;
    }
}

bool FfmpegDecoder::reset()
{
    if(!codec_context_)
    {
        LOG_ERROR(name_ + " reset called before open");
        return false;
    }

    avcodec_flush_buffers(codec_context_.get());
    LOG_INFO(name_ + " reset");
    return true;
}
