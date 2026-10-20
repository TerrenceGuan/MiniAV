#include "Tests/Support/TestFrameFactory.h"
#include "Tests/Support/TestRunner.h"
#include "Video/VideoFrameMailbox.h"

#include <iostream>

namespace
{

bool test_frame_lifetime_and_generation_filter()
{
    VideoFrameMailbox mailbox;
    auto source = miniav::test::make_yuv420p_frame();

    if(!source || !mailbox.publish(*source, 0))
    {
        std::cerr << "failed to publish the initial frame\n";
        return false;
    }

    source.reset();
    auto first = mailbox.try_take();

    if(!first || !first->data ||
       first->data->width != 16 || first->generation != 0)
    {
        std::cerr << "mailbox did not retain an independent frame reference\n";
        return false;
    }

    if(mailbox.try_take().has_value())
    {
        std::cerr << "mailbox was not empty after taking its frame\n";
        return false;
    }

    mailbox.reset_generation(1);
    auto next = miniav::test::make_yuv420p_frame();

    if(!next)
    {
        return false;
    }

    if(mailbox.publish(*next, 0))
    {
        std::cerr << "mailbox accepted a stale generation\n";
        return false;
    }

    if(!mailbox.publish(*next, 1))
    {
        std::cerr << "mailbox rejected the current generation\n";
        return false;
    }

    auto second = mailbox.try_take();
    return second && second->data && second->generation == 1;
}

} // namespace

int main()
{
    const miniav::test::TestCase tests[] = {
        {"frame lifetime and generation filter", test_frame_lifetime_and_generation_filter}
    };

    return miniav::test::run_test_cases("VideoFrameMailbox", tests);
}
