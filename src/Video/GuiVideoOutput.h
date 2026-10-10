
#pragma once

#include "Common/Logger.h"
#include "Video/VideoOutput.h"
#include "Video/VideoFrameMailbox.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

class GuiVideoOutput final : public VideoOutput
{
public:
    explicit GuiVideoOutput(std::shared_ptr<VideoFrameMailbox> mailbox)
        : mailbox_(std::move(mailbox))
    {
    }

    bool open(int width, int height) override
    {
        if(!mailbox_ || width <= 0 || height <= 0)
        {
            return false;
        }

        opened_ = true;
        return true;
    }

    void set_generation(std::uint64_t generation) override
    {
        if(mailbox_)
        {
            mailbox_->reset_generation(generation);
            generation_.store(mailbox_->generation(),std::memory_order_release);
            first_frame_logged_.store(false, std::memory_order_release);
        }
    }

    bool render(const AVFrame& frame) override
    {
        if(!opened_ || !mailbox_)
        {
            return false;
        }

        return mailbox_->publish(frame, generation_);
    }

    bool render(const AVFrame& frame, std::uint64_t generation) override
    {
        if(!opened_ || !mailbox_)
        {
            return false;
        }

        if(generation != mailbox_->generation())
        {
            // Seek 已切换，旧帧被正常淘汰，
            // 不能作为播放器错误。
            return true;
        }

        const bool published = mailbox_->publish(frame,generation);

        if(!published)
        {
            LOG_WARN(
                "GUI frame publish failed: generation=" +
                std::to_string(generation) +
                ", mailboxGeneration=" +
                std::to_string(mailbox_->generation())
            );
        }
        else if(!first_frame_logged_.exchange(
                    true,
                    std::memory_order_acq_rel))
        {
            LOG_INFO(
                "GUI first frame published: generation=" +
                std::to_string(generation)
            );
        }

        // publish 与 Seek 可能并发。
        // 如果 Seek 已切换，发布失败视为旧帧淘汰。
        if(!published && generation != mailbox_->generation())
        {
            return true;
        }

        return published;
    }

    void close() override
    {
        opened_ = false;
    }

private:
    std::shared_ptr<VideoFrameMailbox> mailbox_;

    std::atomic<std::uint64_t> generation_{0};
    std::atomic<bool> first_frame_logged_{false};
    bool opened_ = false;
};
