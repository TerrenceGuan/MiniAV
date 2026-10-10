
#include "Video/GuiVideoOutput.h"

#include <cassert>
#include <memory>

int main()
{
    auto mailbox = std::make_shared<VideoFrameMailbox>();

    GuiVideoOutput output(mailbox);

    assert(output.open(16, 16));

    AVFrame* frame = av_frame_alloc();
    assert(frame != nullptr);

    frame->format = AV_PIX_FMT_YUV420P;
    frame->width = 16;
    frame->height = 16;

    assert(av_frame_get_buffer(frame, 32) == 0);

    output.set_generation(0);

    assert(output.render(*frame));

    auto first = mailbox->try_take();

    assert(first.has_value());
    assert(first->generation == 0);
    assert(first->data != nullptr);

    output.set_generation(1);

    assert(!mailbox->try_take().has_value());

    assert(output.render(*frame));

    auto second = mailbox->try_take();

    assert(second.has_value());
    assert(second->generation == 1);

    av_frame_free(&frame);

    // 已经交付给 GUI 的引用依然有效。
    assert(second->data->width == 16);

    output.close();

    return 0;
}
