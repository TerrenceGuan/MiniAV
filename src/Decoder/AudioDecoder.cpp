#include "Decoder/AudioDecoder.h"
#include "Common/Logger.h"
AudioDecoder::AudioDecoder()
{

}

AudioDecoder::~AudioDecoder() = default;

DecoderStatus AudioDecoder::open(const AVCodecParameters * codec_parameters)
{

    if(!codec_parameters)
    {
        return DecoderStatus::InvalidParameters;
    }
    // 根据 codec_id 查找 FFmpeg 中对应的解码器，例如 h264、aac 等。
    const AVCodec * codec = avcodec_find_decoder(codec_parameters->codec_id);

    if(!codec)
    {
        return DecoderStatus::DecoderNotFound;
    }

    // 为找到的解码器创建上下文，后续解码状态都会保存在 codec_context_ 中。
    codec_context_ = make_codec_context(codec);

    if(!codec_context_)
    {
        return DecoderStatus::ContextAllocFailed;
    }

    // 将 AVStream 中的编码参数复制到解码器上下文，告诉解码器输入数据的格式。
    if(avcodec_parameters_to_context(codec_context_.get(), codec_parameters) < 0)
    {
        return DecoderStatus::ParametersCopyFailed;
    }

    // 打开解码器，完成真正的解码环境初始化。
    if(avcodec_open2(codec_context_.get(),codec,nullptr) < 0)
    {
        LOG_ERROR("AudioDecoder open codec failed");

        return DecoderStatus::DecoderOpenFailed;
    }

    LOG_INFO("AudioDecoder initialized");

    return DecoderStatus::Ok;
}

DecodeResult AudioDecoder::decode(const AVPacket& packet, FrameCallback callback)
{
    if(!codec_context_)
    {
        LOG_ERROR("AudioDecoder decode called before open");
        return DecodeResult::Error;
    }

    // 内部自建帧，删除外部传入frame参数
    auto frame = make_frame();

    if(!frame)
    {
        return DecodeResult::Error;
    }

    // 将压缩音频包送入解码器，解码器会根据内部状态决定是否能输出一帧原始音频帧。
    int ret = avcodec_send_packet(codec_context_.get(), &packet);

    if(ret < 0)
    {
        LOG_ERROR("AudioDecoder send packet failed");
        return DecodeResult::Error;
    }

    bool got_frame = false;
    // 循环取出所有解码帧
    while((ret = avcodec_receive_frame(codec_context_.get(), frame.get())) == 0)
    {
        got_frame = true;

        if(callback)
        {
            auto output_frame = AVFramePtr(av_frame_clone(frame.get()));

            if(!output_frame)
            {
                LOG_ERROR("AudioDecoder frame clone failed");
                return DecodeResult::Error;
            }

            callback(std::move(output_frame));
        }
        av_frame_unref(frame.get());
    }

    if(ret == AVERROR(EAGAIN))
    {
        // EAGAIN 表示当前 packet 还不足以输出一帧，需要继续送入更多 packet。
        return got_frame ? DecodeResult::FrameReady : DecodeResult::NeedMorePacket;
    }

    if(ret < 0)
    {
        LOG_ERROR("AudioDecoder receive frame failed");
        return DecodeResult::Error;
    }

    return got_frame ? DecodeResult::FrameReady : DecodeResult::Error;
}

bool AudioDecoder::flush(FrameCallback callback)
{
    if(!codec_context_)
    {
        LOG_ERROR("AudioDecoder flush called before open");
        return false;
    }

    int ret = avcodec_send_packet(codec_context_.get(), nullptr);

    if(ret < 0 && ret != AVERROR_EOF)
    {
        LOG_ERROR("AudioDecoder flush send packet failed");
        return false;
    }

    auto frame = make_frame();

    if(!frame)
    {
        LOG_ERROR("AudioDecoder flush frame allocation failed");
        return false;
    }

    while(true)
    {
        ret = avcodec_receive_frame(codec_context_.get(), frame.get());

        if(ret == 0)
        {
            if(callback)
            {
                auto output_frame = AVFramePtr(av_frame_clone(frame.get()));

                if(!output_frame)
                {
                    LOG_ERROR("AudioDecoder flush frame clone failed");
                    return false;
                }

                callback(std::move(output_frame));
            }

            av_frame_unref(frame.get());

            continue;
        }

        if(ret == AVERROR_EOF || ret == AVERROR(EAGAIN))
        {
            return true;
        }

        LOG_ERROR("AudioDecoder flush receive frame failed");
        return false;
    }
}

bool AudioDecoder::reset()
{
    if(!codec_context_)
    {
        LOG_ERROR("AudioDecoder reset called before open");
        return false;
    }

    avcodec_flush_buffers(codec_context_.get());

    LOG_INFO("AudioDecoder reset");

    return true;
}