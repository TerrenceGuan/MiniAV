
#include "Video/VideoFrameMailbox.h"

#include <cassert>

int main()
{
    VideoFrameMailbox mailbox;

    AVFrame* source = av_frame_alloc();
    assert(source != nullptr);

    source->format = AV_PIX_FMT_YUV420P;
    source->width = 16;
    source->height = 16;

    assert(av_frame_get_buffer(source, 32) == 0);

    // 测试：独立帧引用在原始帧释放后仍然有效。
    assert(mailbox.publish(*source, 0));

    av_frame_free(&source);

    auto first = mailbox.try_take();

    assert(first.has_value());
    assert(first->data != nullptr);
    assert(first->data->width == 16);
    assert(first->generation == 0);

    // 测试：取走之后 Mailbox 为空。
    assert(!mailbox.try_take().has_value());

    // 测试：切换 generation 后拒绝旧帧。
    mailbox.reset_generation(1);

    AVFrame* another = av_frame_alloc();
    assert(another != nullptr);

    another->format = AV_PIX_FMT_YUV420P;
    another->width = 16;
    another->height = 16;

    // 分配实际的 FFmpeg 视频帧缓冲。
    assert(av_frame_get_buffer(another, 32) == 0);

    // 旧 generation 必须被拒绝。
    assert(!mailbox.publish(*another, 0));

    // 当前 generation 必须被接受。
    assert(mailbox.publish(*another, 1));

    av_frame_free(&another);

    auto second = mailbox.try_take();

    assert(second.has_value());
    assert(second->generation == 1);

    return 0;
}

