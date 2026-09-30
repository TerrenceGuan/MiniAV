#pragma once

// 表示 Decoder 初始化过程的结果，更容易看出失败发生在哪一步。
enum class DecoderStatus
{
    // 解码器初始化成功。
    Ok,

    // 传入的初始化参数非法、缺失或格式错误
    InvalidParameters,

    // 根据 codec_id 没有找到对应的 FFmpeg 解码器。
    DecoderNotFound,

    // 创建 AVCodecContext 失败，通常表示内存或解码器上下文分配失败。
    ContextAllocFailed,

    // 将 AVCodecParameters 复制到 AVCodecContext 失败。
    ParametersCopyFailed,

    // 打开解码器失败，说明解码器上下文还不能正式用于解码。
    DecoderOpenFailed
};

enum class DecodeResult
{
    // 成功获得一帧AVFrame
    FrameReady,

    // decoder暂时没有输出，需要继续输入packet
    NeedMorePacket,

    // 解码过程中发生错误
    Error
};

enum class DemuxResult
{
    //End of File
    Eof,
    //主动停止（例如用户暂停、退出或 Seek 操作）
    Stopped,
    //发生错误
    Error
};