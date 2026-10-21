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

    output.close();
    return true;
}

bool test_open_and_close_contract()
{
    auto frame = miniav::test::make_yuv420p_frame();

    if(!frame)
    {
        return false;
    }

    GuiVideoOutput missing_mailbox(nullptr);

    if(missing_mailbox.open(16, 16))
    {
        std::cerr << "GUI output accepted a missing mailbox\n";
        return false;
    }

    auto mailbox = std::make_shared<VideoFrameMailbox>();
    GuiVideoOutput output(mailbox);

    if(output.open(0, 16) || output.open(16, 0) || output.render(*frame))
    {
        std::cerr << "GUI output accepted an invalid pre-open operation\n";
        return false;
    }

    if(!output.open(16, 16) || !output.render(*frame))
    {
        return false;
    }

    output.close();

    if(output.render(*frame))
    {
        std::cerr << "GUI output rendered after close\n";
        return false;
    }

    return true;
}

} // namespace

int main()
{
    const miniav::test::TestCase tests[] = {
        {"render publishes current generation", test_render_publishes_current_generation},
        {"open and close contract", test_open_and_close_contract}
    };

    return miniav::test::run_test_cases("GuiVideoOutput", tests);
}
