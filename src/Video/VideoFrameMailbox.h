
#pragma once

#include "Ffmpeg/FfmpegWrapper.h"

#include <libavutil/frame.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

class VideoFrameMailbox
{
public:
    struct FrameDeleter
    {
        void operator()(AVFrame* frame) const
        {
            av_frame_free(&frame);
        }
    };

    using FramePtr = std::unique_ptr<AVFrame, FrameDeleter>;

    struct Frame
    {
        FramePtr data;
        std::uint64_t generation = 0;
    };

    VideoFrameMailbox() = default;

    VideoFrameMailbox(const VideoFrameMailbox&) = delete;
    VideoFrameMailbox& operator=(const VideoFrameMailbox&) = delete;

    // 新的播放代次开始时调用。
    // 丢弃旧代次尚未被 GUI 取走的画面。
    void reset_generation(std::uint64_t generation)
    {
        std::lock_guard<std::mutex> lock(mutex_);

        // 迟到的旧 generation 不能让 Mailbox 倒退。
        if(generation < generation_)
        {
            return;
        }

        if(generation == generation_)
        {
            return;
        }

        generation_ = generation;
        latest_frame_.reset();
    }

    // Worker 调用。通过 FFmpeg 引用管理保留帧数据。
    // 只接受当前 generation 的帧。
    bool publish(const AVFrame& source,std::uint64_t generation)
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if(generation != generation_)
        {
            return false;
        }

        FramePtr copy(av_frame_clone(&source));

        if(!copy)
        {
            return false;
        }

        // 最多保留一帧，新帧覆盖旧帧。
        latest_frame_ = std::move(copy);

        return true;
    }

    // GUI 调用。没有新帧时立即返回。
    std::optional<Frame> try_take()
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if(!latest_frame_)
        {
            return std::nullopt;
        }

        Frame result;
        result.data = std::move(latest_frame_);
        result.generation = generation_;

        return result;
    }

    std::uint64_t generation() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return generation_;
    }

private:
    mutable std::mutex mutex_;

    FramePtr latest_frame_;

    std::uint64_t generation_ = 0;
};
