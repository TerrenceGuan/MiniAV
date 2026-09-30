
#include "Audio/AudioBuffer.h"
#include "Ffmpeg/FfmpegWrapper.h"
#include "Queue/AudioQueue.h"
#include "Queue/FrameQueue.h"

#include <chrono>
#include <cmath>
#include <future>
#include <iostream>
#include <limits>
#include <memory>

namespace
{

using namespace std::chrono_literals;

constexpr std::size_t kUnboundedBytes =
    std::numeric_limits<std::size_t>::max();
constexpr double kUnboundedDurationSeconds = 1.0e30;

AudioQueue make_audio_queue(std::size_t max_items)
{
    return AudioQueue(
        max_items,
        kUnboundedBytes,
        kUnboundedBytes,
        kUnboundedDurationSeconds,
        kUnboundedDurationSeconds);
}

FrameQueue make_frame_queue(std::size_t max_items)
{
    return FrameQueue(
        max_items,
        kUnboundedBytes,
        kUnboundedBytes);
}

std::unique_ptr<AudioBuffer> make_test_audio_buffer()
{
    return std::make_unique<AudioBuffer>();
}

bool test_audio_queue_finish_drains()
{
    AudioQueue queue = make_audio_queue(2);

    auto buffer = make_test_audio_buffer();

    if(queue.push(std::move(buffer)) != QueuePushResult::Pushed)
    {
        std::cerr << "AudioQueue finish drain: push failed\n";
        return false;
    }

    queue.finish();

    std::unique_ptr<AudioBuffer> consumed;

    if(queue.pop(consumed) != QueuePopResult::Item || !consumed)
    {
        std::cerr << "AudioQueue finish drain: queued item was not drained\n";
        return false;
    }

    std::unique_ptr<AudioBuffer> drained;

    if(queue.pop(drained) != QueuePopResult::Drained)
    {
        std::cerr << "AudioQueue finish drain: queue did not report Drained\n";
        return false;
    }

    return true;
}

bool test_audio_queue_finish_rejects_push()
{
    AudioQueue queue = make_audio_queue(2);

    queue.finish();

    auto buffer = make_test_audio_buffer();

    if(queue.push(std::move(buffer)) != QueuePushResult::Finished)
    {
        std::cerr << "AudioQueue finish reject: push was not rejected\n";
        return false;
    }

    return true;
}

bool test_audio_queue_cancel()
{
    AudioQueue queue = make_audio_queue(2);

    auto buffer = make_test_audio_buffer();

    if(queue.push(std::move(buffer)) != QueuePushResult::Pushed)
    {
        std::cerr << "AudioQueue cancel: initial push failed\n";
        return false;
    }

    queue.cancel();

    std::unique_ptr<AudioBuffer> consumed;

    if(queue.pop(consumed) != QueuePopResult::Cancelled)
    {
        std::cerr << "AudioQueue cancel: pop did not report Cancelled\n";
        return false;
    }

    if(consumed)
    {
        std::cerr << "AudioQueue cancel: stale item was returned\n";
        return false;
    }

    return true;
}

bool test_audio_queue_clear()
{
    AudioQueue queue = make_audio_queue(2);

    auto first = make_test_audio_buffer();

    if(queue.push(std::move(first)) != QueuePushResult::Pushed)
    {
        std::cerr << "AudioQueue clear: initial push failed\n";
        return false;
    }

    queue.clear();

    if(!queue.empty())
    {
        std::cerr << "AudioQueue clear: queue was not emptied\n";
        return false;
    }

    auto second = make_test_audio_buffer();

    if(queue.push(std::move(second)) != QueuePushResult::Pushed)
    {
        std::cerr << "AudioQueue clear: queue did not remain open\n";
        return false;
    }

    return true;
}

bool test_audio_queue_finish_wakes_consumer()
{
    AudioQueue queue = make_audio_queue(1);

    auto blocked_pop = std::async(
        std::launch::async,
        [&queue]()
        {
            std::unique_ptr<AudioBuffer> buffer;
            return queue.pop(buffer);
        }
    );

    if(blocked_pop.wait_for(50ms) != std::future_status::timeout)
    {
        std::cerr << "AudioQueue finish wake: pop did not block\n";
        return false;
    }

    queue.finish();

    if(blocked_pop.wait_for(1s) != std::future_status::ready)
    {
        std::cerr << "AudioQueue finish wake: blocked pop was not released\n";
        return false;
    }

    if(blocked_pop.get() != QueuePopResult::Drained)
    {
        std::cerr << "AudioQueue finish wake: pop did not return Drained\n";
        return false;
    }

    return true;
}

bool test_audio_queue_cancel_wakes_consumer()
{
    AudioQueue queue = make_audio_queue(1);

    auto blocked_pop = std::async(
        std::launch::async,
        [&queue]()
        {
            std::unique_ptr<AudioBuffer> buffer;
            return queue.pop(buffer);
        }
    );

    if(blocked_pop.wait_for(50ms) != std::future_status::timeout)
    {
        std::cerr << "AudioQueue cancel wake: pop did not block\n";
        return false;
    }

    queue.cancel();

    if(blocked_pop.wait_for(1s) != std::future_status::ready)
    {
        std::cerr << "AudioQueue cancel wake: blocked pop was not released\n";
        return false;
    }

    if(blocked_pop.get() != QueuePopResult::Cancelled)
    {
        std::cerr << "AudioQueue cancel wake: pop did not return Cancelled\n";
        return false;
    }

    return true;
}

bool test_audio_queue_clear_wakes_producer()
{
    AudioQueue queue = make_audio_queue(1);

    auto first = make_test_audio_buffer();

    if(queue.push(std::move(first)) != QueuePushResult::Pushed)
    {
        std::cerr << "AudioQueue clear wake: initial push failed\n";
        return false;
    }

    auto blocked_push = std::async(
        std::launch::async,
        [&queue]()
        {
            auto second = make_test_audio_buffer();
            return queue.push(std::move(second));
        }
    );

    if(blocked_push.wait_for(50ms) != std::future_status::timeout)
    {
        std::cerr << "AudioQueue clear wake: push did not block\n";
        return false;
    }

    queue.clear();

    if(blocked_push.wait_for(1s) != std::future_status::ready)
    {
        std::cerr << "AudioQueue clear wake: blocked push was not released\n";
        return false;
    }

    if(blocked_push.get() != QueuePushResult::Pushed)
    {
        std::cerr << "AudioQueue clear wake: push did not succeed after clear\n";
        return false;
    }

    return true;
}

bool test_frame_queue_finish_drains()
{
    FrameQueue queue = make_frame_queue(2);

    auto frame = make_frame();

    if(!frame)
    {
        std::cerr << "FrameQueue finish drain: frame allocation failed\n";
        return false;
    }

    if(queue.push(std::move(frame)) != QueuePushResult::Pushed)
    {
        std::cerr << "FrameQueue finish drain: push failed\n";
        return false;
    }

    queue.finish();

    AVFramePtr consumed;

    if(queue.pop(consumed) != QueuePopResult::Item || !consumed)
    {
        std::cerr << "FrameQueue finish drain: queued frame was not drained\n";
        return false;
    }

    AVFramePtr drained;

    if(queue.pop(drained) != QueuePopResult::Drained)
    {
        std::cerr << "FrameQueue finish drain: queue did not report Drained\n";
        return false;
    }

    return true;
}

bool test_frame_queue_finish_rejects_push()
{
    FrameQueue queue = make_frame_queue(2);

    queue.finish();

    auto frame = make_frame();

    if(!frame)
    {
        std::cerr << "FrameQueue finish reject: frame allocation failed\n";
        return false;
    }

    if(queue.push(std::move(frame)) != QueuePushResult::Finished)
    {
        std::cerr << "FrameQueue finish reject: push was not rejected\n";
        return false;
    }

    return true;
}

bool test_frame_queue_cancel()
{
    FrameQueue queue = make_frame_queue(2);

    auto frame = make_frame();

    if(!frame)
    {
        std::cerr << "FrameQueue cancel: frame allocation failed\n";
        return false;
    }

    if(queue.push(std::move(frame)) != QueuePushResult::Pushed)
    {
        std::cerr << "FrameQueue cancel: initial push failed\n";
        return false;
    }

    queue.cancel();

    AVFramePtr consumed;

    if(queue.pop(consumed) != QueuePopResult::Cancelled)
    {
        std::cerr << "FrameQueue cancel: pop did not report Cancelled\n";
        return false;
    }

    if(consumed)
    {
        std::cerr << "FrameQueue cancel: stale frame was returned\n";
        return false;
    }

    return true;
}

bool test_frame_queue_clear()
{
    FrameQueue queue = make_frame_queue(2);

    auto first = make_frame();

    if(!first)
    {
        std::cerr << "FrameQueue clear: frame allocation failed\n";
        return false;
    }

    if(queue.push(std::move(first)) != QueuePushResult::Pushed)
    {
        std::cerr << "FrameQueue clear: initial push failed\n";
        return false;
    }

    queue.clear();

    if(!queue.empty())
    {
        std::cerr << "FrameQueue clear: queue was not emptied\n";
        return false;
    }

    auto second = make_frame();

    if(!second)
    {
        std::cerr << "FrameQueue clear: second frame allocation failed\n";
        return false;
    }

    if(queue.push(std::move(second)) != QueuePushResult::Pushed)
    {
        std::cerr << "FrameQueue clear: queue did not remain open\n";
        return false;
    }

    return true;
}

bool test_frame_queue_finish_wakes_consumer()
{
    FrameQueue queue = make_frame_queue(1);

    auto blocked_pop = std::async(
        std::launch::async,
        [&queue]()
        {
            AVFramePtr frame;
            return queue.pop(frame);
        }
    );

    if(blocked_pop.wait_for(50ms) != std::future_status::timeout)
    {
        std::cerr << "FrameQueue finish wake: pop did not block\n";
        return false;
    }

    queue.finish();

    if(blocked_pop.wait_for(1s) != std::future_status::ready)
    {
        std::cerr << "FrameQueue finish wake: blocked pop was not released\n";
        return false;
    }

    if(blocked_pop.get() != QueuePopResult::Drained)
    {
        std::cerr << "FrameQueue finish wake: pop did not return Drained\n";
        return false;
    }

    return true;
}

bool test_frame_queue_cancel_wakes_consumer()
{
    FrameQueue queue = make_frame_queue(1);

    auto blocked_pop = std::async(
        std::launch::async,
        [&queue]()
        {
            AVFramePtr frame;
            return queue.pop(frame);
        }
    );

    if(blocked_pop.wait_for(50ms) != std::future_status::timeout)
    {
        std::cerr << "FrameQueue cancel wake: pop did not block\n";
        return false;
    }

    queue.cancel();

    if(blocked_pop.wait_for(1s) != std::future_status::ready)
    {
        std::cerr << "FrameQueue cancel wake: blocked pop was not released\n";
        return false;
    }

    if(blocked_pop.get() != QueuePopResult::Cancelled)
    {
        std::cerr << "FrameQueue cancel wake: pop did not return Cancelled\n";
        return false;
    }

    return true;
}

bool test_frame_queue_clear_wakes_producer()
{
    FrameQueue queue = make_frame_queue(1);

    auto first = make_frame();

    if(!first)
    {
        std::cerr << "FrameQueue clear wake: frame allocation failed\n";
        return false;
    }

    if(queue.push(std::move(first)) != QueuePushResult::Pushed)
    {
        std::cerr << "FrameQueue clear wake: initial push failed\n";
        return false;
    }

    auto blocked_push = std::async(
        std::launch::async,
        [&queue]()
        {
            auto second = make_frame();

            if(!second)
            {
                return QueuePushResult::Cancelled;
            }

            return queue.push(std::move(second));
        }
    );

    if(blocked_push.wait_for(50ms) != std::future_status::timeout)
    {
        std::cerr << "FrameQueue clear wake: push did not block\n";
        return false;
    }

    queue.clear();

    if(blocked_push.wait_for(1s) != std::future_status::ready)
    {
        std::cerr << "FrameQueue clear wake: blocked push was not released\n";
        return false;
    }

    if(blocked_push.get() != QueuePushResult::Pushed)
    {
        std::cerr << "FrameQueue clear wake: push did not succeed after clear\n";
        return false;
    }

    return true;
}

}

bool test_frame_queue_finish_wakes_producer()
{
    FrameQueue queue = make_frame_queue(1);

    auto first = make_frame();

    if(!first)
    {
        return false;
    }

    if(queue.push(std::move(first)) != QueuePushResult::Pushed)
    {
        return false;
    }

    auto blocked_push = std::async(
        std::launch::async,
        [&queue]()
        {
            auto second = make_frame();

            if(!second)
            {
                return QueuePushResult::Cancelled;
            }

            return queue.push(std::move(second));
        }
    );

    if(blocked_push.wait_for(50ms) != std::future_status::timeout)
    {
        std::cerr << "FrameQueue finish wake producer: push did not block\n";
        return false;
    }

    queue.finish();

    if(blocked_push.wait_for(1s) != std::future_status::ready)
    {
        std::cerr << "FrameQueue finish wake producer: blocked push was not released\n";
        return false;
    }

    if(blocked_push.get() != QueuePushResult::Finished)
    {
        std::cerr << "FrameQueue finish wake producer: push did not return Finished\n";
        return false;
    }

    return true;
}

bool test_queue_metrics_keep_lifetime_peaks()
{
    AudioQueue audio_queue(
        10,
        10000,
        5000,
        10.0,
        5.0);

    for(int index = 0; index < 2; ++index)
    {
        auto buffer = std::make_unique<AudioBuffer>();
        buffer->sample_rate = 1000;
        buffer->channels = 1;
        buffer->samples = 100;
        buffer->data.resize(200);

        if(audio_queue.push(std::move(buffer)) != QueuePushResult::Pushed)
        {
            return false;
        }
    }

    QueueMetrics audio_metrics = audio_queue.metrics();

    if(audio_metrics.current_items != 2 ||
       audio_metrics.current_bytes != 400 ||
       audio_metrics.peak_items != 2 ||
       audio_metrics.peak_bytes != 400 ||
       std::abs(audio_metrics.peak_duration_seconds - 0.2) > 0.000001)
    {
        std::cerr << "AudioQueue metrics did not record expected peaks\n";
        return false;
    }

    std::unique_ptr<AudioBuffer> consumed;
    audio_queue.pop(consumed);
    audio_queue.clear();
    audio_metrics = audio_queue.metrics();

    if(audio_metrics.current_items != 0 ||
       audio_metrics.current_bytes != 0 ||
       audio_metrics.peak_items != 2 ||
       audio_metrics.peak_bytes != 400)
    {
        std::cerr << "AudioQueue clear erased lifetime peaks\n";
        return false;
    }

    FrameQueue frame_queue(10, 10000, 5000);

    for(int index = 0; index < 2; ++index)
    {
        auto frame = make_frame();
        frame->format = AV_PIX_FMT_YUV420P;
        frame->width = 16;
        frame->height = 16;

        if(frame_queue.push(std::move(frame)) != QueuePushResult::Pushed)
        {
            return false;
        }
    }

    const QueueMetrics frame_metrics = frame_queue.metrics();

    if(frame_metrics.current_items != 2 ||
       frame_metrics.peak_items != 2 ||
       frame_metrics.current_bytes != 768 ||
       frame_metrics.peak_bytes != 768)
    {
        std::cerr << "FrameQueue metrics did not record expected peaks\n";
        return false;
    }

    return true;
}

int main()
{
    if(!test_audio_queue_finish_drains() ||
       !test_audio_queue_finish_rejects_push() ||
       !test_audio_queue_cancel() ||
       !test_audio_queue_clear() ||
       !test_audio_queue_finish_wakes_consumer() ||
       !test_audio_queue_cancel_wakes_consumer() ||
       !test_audio_queue_clear_wakes_producer() ||
       !test_frame_queue_finish_drains() ||
       !test_frame_queue_finish_rejects_push() ||
       !test_frame_queue_cancel() ||
       !test_frame_queue_clear() ||
       !test_frame_queue_finish_wakes_consumer() ||
       !test_frame_queue_cancel_wakes_consumer() ||
       !test_frame_queue_clear_wakes_producer() ||
       !test_frame_queue_finish_wakes_producer() ||
       !test_queue_metrics_keep_lifetime_peaks())
    {
        return 1;
    }

    std::cout << "queue contract checks passed\n";

    return 0;
}
