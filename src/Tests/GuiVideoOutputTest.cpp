#include "Tests/Support/TestFrameFactory.h"
#include "Tests/Support/TestRunner.h"
#include "Video/GuiVideoOutput.h"

#include <iostream>
#include <memory>

namespace
{

bool test_render_publishes_current_generation()
{
    auto mailbox = std::make_shared<VideoFrameMailbox>();
    GuiVideoOutput output(mailbox);
    auto frame = miniav::test::make_yuv420p_frame();

    if(!frame || !output.open(16, 16))
    {
        return false;
    }

    output.set_generation(0);

    if(!output.render(*frame))
    {
        std::cerr << "initial GUI render failed\n";
        return false;
    }

    auto first = mailbox->try_take();

    if(!first || !first->data || first->generation != 0)
    {
        std::cerr << "initial frame was not published\n";
        return false;
    }

    output.set_generation(1);

    if(mailbox->try_take().has_value() || !output.render(*frame))
    {
        std::cerr << "generation reset or second render failed\n";
        return false;
    }

    auto second = mailbox->try_take();

    if(!second || !second->data ||
       second->generation != 1 || second->data->width != 16)
    {
        std::cerr << "current-generation frame was not retained\n";
        return false;
    }

    frame.reset();

    if(second->data->width != 16)
    {
        std::cerr << "GUI frame did not retain an independent reference\n";
        return false;
    }

    output.close();
    return true;
}

} // namespace

int main()
{
    const miniav::test::TestCase tests[] = {
        {"render publishes current generation", test_render_publishes_current_generation}
    };

    return miniav::test::run_test_cases("GuiVideoOutput", tests);
}
