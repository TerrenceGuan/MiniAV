#include "Audio/AudioBuffer.h"
#include "Ffmpeg/FfmpegWrapper.h"
#include "Queue/AudioQueue.h"
#include "Queue/BoundedQueue.h"
#include "Queue/FrameQueue.h"
#include "Queue/PacketQueue.h"
#include "Tests/Support/TestRunner.h"

#include <chrono>
#include <cmath>
#include <future>
#include <iostream>
#include <limits>
#include <memory>

namespace
{

using namespace std::chrono_literals;

struct TestItem
{
    int value = 0;
    std::size_t bytes = 0;
    double duration_seconds = 0.0;
};

using TestQueue = BoundedQueue<TestItem>;

TestQueue make_test_queue(std::size_t max_items)
{
    BoundedQueueLimits limits;
    limits.max_items = max_items;
    limits.high_watermark_bytes = std::numeric_limits<std::size_t>::max();
    limits.low_watermark_bytes = std::numeric_limits<std::size_t>::max();
    limits.high_watermark_duration_seconds =
        std::numeric_limits<double>::max();
    limits.low_watermark_duration_seconds =
        std::numeric_limits<double>::max();

    return TestQueue(
        limits,
        [](const TestItem& item)
        {
            return QueueItemMeasurement{
                item.bytes,
                item.duration_seconds};
        });
}

std::unique_ptr<AudioBuffer> make_audio_buffer(
    int samples = 100,
    int sample_rate = 1000)
{
    auto buffer = std::make_unique<AudioBuffer>();
    buffer->sample_rate = sample_rate;
    buffer->channels = 1;
    buffer->samples = samples;
    buffer->data.resize(
        static_cast<std::size_t>(samples) * sizeof(std::int16_t));
    return buffer;
}

bool expect_blocked(
    std::future<QueuePushResult>& operation,
    const char* operation_name)
{
    if(operation.wait_for(50ms) == std::future_status::timeout)
    {
        return true;
    }

    std::cerr << operation_name << " did not block\n";
    return false;
}

bool expect_blocked(
    std::future<QueuePopResult>& operation,
    const char* operation_name)
{
    if(operation.wait_for(50ms) == std::future_status::timeout)
    {
        return true;
    }

    std::cerr << operation_name << " did not block\n";
    return false;
}

template<typename Result>
bool expect_released(
    std::future<Result>& operation,
    Result expected,
    const char* operation_name)
{
    if(operation.wait_for(1s) != std::future_status::ready)
    {
        std::cerr << operation_name << " was not released\n";
        return false;
    }

    if(operation.get() != expected)
    {
        std::cerr << operation_name << " returned an unexpected result\n";
        return false;
    }

    return true;
}

bool test_finish_drains_and_rejects_push()
{
    TestQueue queue = make_test_queue(2);

    if(queue.push({1, 10, 0.1}) != QueuePushResult::Pushed)
    {
        return false;
    }

    queue.finish();

    if(queue.push({2, 20, 0.2}) != QueuePushResult::Finished ||
       !queue.finished())
    {
        return false;
    }

    TestItem item;

    return queue.pop(item) == QueuePopResult::Item &&
           item.value == 1 &&
           queue.pop(item) == QueuePopResult::Drained;
}

bool test_cancel_discards_and_rejects_push()
{
    TestQueue queue = make_test_queue(2);

    if(queue.push({1, 10, 0.1}) != QueuePushResult::Pushed)
    {
        return false;
    }

    queue.cancel();
    TestItem item;

    return queue.empty() &&
           queue.pop(item) == QueuePopResult::Cancelled &&
           queue.push({2, 20, 0.2}) == QueuePushResult::Cancelled;
}

bool test_clear_keeps_queue_open()
{
    TestQueue queue = make_test_queue(2);

    if(queue.push({1, 10, 0.1}) != QueuePushResult::Pushed)
    {
        return false;
    }

    queue.clear();

    if(!queue.empty() ||
       queue.push({2, 20, 0.2}) != QueuePushResult::Pushed)
    {
        return false;
    }

    TestItem item;
    return queue.pop(item) == QueuePopResult::Item && item.value == 2;
}

bool test_finish_wakes_consumer()
{
    TestQueue queue = make_test_queue(1);
    auto blocked_pop = std::async(
        std::launch::async,
        [&queue]()
        {
            TestItem item;
            return queue.pop(item);
        });

    if(!expect_blocked(blocked_pop, "finish consumer"))
    {
        queue.cancel();
        return false;
    }

    queue.finish();
    return expect_released(
        blocked_pop,
        QueuePopResult::Drained,
        "finish consumer");
}

bool test_cancel_wakes_consumer()
{
    TestQueue queue = make_test_queue(1);
    auto blocked_pop = std::async(
        std::launch::async,
        [&queue]()
        {
            TestItem item;
            return queue.pop(item);
        });

    if(!expect_blocked(blocked_pop, "cancel consumer"))
    {
        queue.cancel();
        return false;
    }

    queue.cancel();
    return expect_released(
        blocked_pop,
        QueuePopResult::Cancelled,
        "cancel consumer");
}

bool test_clear_wakes_producer()
{
    TestQueue queue = make_test_queue(1);

    if(queue.push({1, 10, 0.1}) != QueuePushResult::Pushed)
    {
        return false;
    }

    auto blocked_push = std::async(
        std::launch::async,
        [&queue]()
        {
            return queue.push({2, 20, 0.2});
        });

    if(!expect_blocked(blocked_push, "clear producer"))
    {
        queue.cancel();
        return false;
    }

    queue.clear();

    if(!expect_released(
           blocked_push,
           QueuePushResult::Pushed,
           "clear producer"))
    {
        return false;
    }

    TestItem item;
    return queue.pop(item) == QueuePopResult::Item && item.value == 2;
}

bool test_finish_wakes_producer()
{
    TestQueue queue = make_test_queue(1);

    if(queue.push({1, 10, 0.1}) != QueuePushResult::Pushed)
    {
        return false;
    }

    auto blocked_push = std::async(
        std::launch::async,
        [&queue]()
        {
            return queue.push({2, 20, 0.2});
        });

    if(!expect_blocked(blocked_push, "finish producer"))
    {
        queue.cancel();
        return false;
    }

    queue.finish();
    return expect_released(
        blocked_push,
        QueuePushResult::Finished,
        "finish producer");
}

bool test_metrics_keep_lifetime_peaks()
{
    TestQueue queue = make_test_queue(10);

    if(queue.push({1, 100, 0.1}) != QueuePushResult::Pushed ||
       queue.push({2, 300, 0.2}) != QueuePushResult::Pushed)
    {
        return false;
    }

    QueueMetrics metrics = queue.metrics();

    if(metrics.current_items != 2 ||
       metrics.current_bytes != 400 ||
       metrics.peak_items != 2 ||
       metrics.peak_bytes != 400 ||
       std::abs(metrics.current_duration_seconds - 0.3) > 0.000001 ||
       std::abs(metrics.peak_duration_seconds - 0.3) > 0.000001)
    {
        return false;
    }

    TestItem item;
    queue.pop(item);
    queue.clear();
    metrics = queue.metrics();

    return metrics.current_items == 0 &&
           metrics.current_bytes == 0 &&
           metrics.peak_items == 2 &&
           metrics.peak_bytes == 400 &&
           std::abs(metrics.peak_duration_seconds - 0.3) <= 0.000001;
}

bool test_audio_queue_measurement_and_generation()
{
    AudioQueue queue(
        10,
        10000,
        5000,
        10.0,
        5.0);

    auto buffer = std::make_unique<AudioBuffer>();
    buffer->sample_rate = 1000;
    buffer->channels = 1;
    buffer->samples = 100;
    buffer->generation = 7;
    buffer->data.resize(200);

    if(queue.push(std::move(buffer)) != QueuePushResult::Pushed)
    {
        return false;
    }

    const QueueMetrics metrics = queue.metrics();
    std::unique_ptr<AudioBuffer> consumed;

    return metrics.current_items == 1 &&
           metrics.current_bytes == 200 &&
           std::abs(metrics.current_duration_seconds - 0.1) <= 0.000001 &&
           queue.pop(consumed) == QueuePopResult::Item &&
           consumed &&
           consumed->generation == 7;
}

bool test_frame_queue_measurement_and_generation()
{
    FrameQueue queue(10, 10000, 5000);
    auto frame = make_frame();

    if(!frame)
    {
        return false;
    }

    frame->format = AV_PIX_FMT_YUV420P;
    frame->width = 16;
    frame->height = 16;

    if(queue.push(std::move(frame), 9) != QueuePushResult::Pushed)
    {
        return false;
    }

    const QueueMetrics metrics = queue.metrics();
    AVFramePtr consumed;
    std::uint64_t generation = 0;

    return metrics.current_items == 1 &&
           metrics.current_bytes == 384 &&
           queue.pop(consumed, generation) == QueuePopResult::Item &&
           consumed &&
           generation == 9;
}

bool test_frame_queue_byte_watermark_hysteresis()
{
    FrameQueue queue(20, 1000, 400);

    for(std::uint64_t generation = 1; generation <= 3; ++generation)
    {
        auto frame = make_frame();

        if(!frame)
        {
            return false;
        }

        frame->format = AV_PIX_FMT_YUV420P;
        frame->width = 16;
        frame->height = 16;

        if(queue.push(std::move(frame), generation) != QueuePushResult::Pushed)
        {
            return false;
        }
    }

    auto blocked_push = std::async(
        std::launch::async,
        [&queue]()
        {
            auto frame = make_frame();
            frame->format = AV_PIX_FMT_YUV420P;
            frame->width = 16;
            frame->height = 16;
            return queue.push(std::move(frame), 4);
        });

    if(!expect_blocked(blocked_push, "frame byte watermark"))
    {
        queue.cancel();
        return false;
    }

    AVFramePtr consumed;
    std::uint64_t generation = 0;

    if(queue.pop(consumed, generation) != QueuePopResult::Item ||
       !expect_blocked(blocked_push, "frame byte hysteresis"))
    {
        queue.cancel();
        return false;
    }

    if(queue.pop(consumed, generation) != QueuePopResult::Item)
    {
        queue.cancel();
        return false;
    }

    return expect_released(
        blocked_push,
        QueuePushResult::Pushed,
        "frame byte watermark");
}

bool test_audio_queue_duration_watermark_hysteresis()
{
    AudioQueue queue(
        20,
        std::numeric_limits<std::size_t>::max(),
        std::numeric_limits<std::size_t>::max(),
        0.25,
        0.11);

    for(int i = 0; i < 3; ++i)
    {
        if(queue.push(make_audio_buffer()) != QueuePushResult::Pushed)
        {
            return false;
        }
    }

    auto blocked_push = std::async(
        std::launch::async,
        [&queue]()
        {
            return queue.push(make_audio_buffer());
        });

    if(!expect_blocked(blocked_push, "audio duration watermark"))
    {
        queue.cancel();
        return false;
    }

    std::unique_ptr<AudioBuffer> consumed;

    if(queue.pop(consumed) != QueuePopResult::Item ||
       !expect_blocked(blocked_push, "audio duration hysteresis"))
    {
        queue.cancel();
        return false;
    }

    if(queue.pop(consumed) != QueuePopResult::Item)
    {
        queue.cancel();
        return false;
    }

    return expect_released(
        blocked_push,
        QueuePushResult::Pushed,
        "audio duration watermark");
}

bool test_media_queue_null_inputs_and_packet_generation()
{
    PacketQueue packets(10, 10000, 5000);
    FrameQueue frames(10, 10000, 5000);
    AudioQueue audio(10, 10000, 5000, 10.0, 5.0);

    if(packets.push(AVPacketPtr{}, 1) != QueuePushResult::Cancelled ||
       frames.push(AVFramePtr{}, 2) != QueuePushResult::Cancelled ||
       audio.push(nullptr) != QueuePushResult::Cancelled)
    {
        std::cerr << "media queue accepted a null item\n";
        return false;
    }

    auto packet = make_packet();

    if(!packet || av_new_packet(packet.get(), 64) < 0 ||
       packets.push(std::move(packet), 11) != QueuePushResult::Pushed)
    {
        return false;
    }

    AVPacketPtr consumed;
    std::uint64_t generation = 0;

    return packets.pop(consumed, generation) == QueuePopResult::Item &&
           consumed && consumed->size == 64 && generation == 11;
}

} // namespace

int main()
{
    const miniav::test::TestCase tests[] = {
        {"finish drains and rejects push", test_finish_drains_and_rejects_push},
        {"cancel discards and rejects push", test_cancel_discards_and_rejects_push},
        {"clear keeps queue open", test_clear_keeps_queue_open},
        {"finish wakes consumer", test_finish_wakes_consumer},
        {"cancel wakes consumer", test_cancel_wakes_consumer},
        {"clear wakes producer", test_clear_wakes_producer},
        {"finish wakes producer", test_finish_wakes_producer},
        {"metrics keep lifetime peaks", test_metrics_keep_lifetime_peaks},
        {"AudioQueue measurement and generation", test_audio_queue_measurement_and_generation},
        {"FrameQueue measurement and generation", test_frame_queue_measurement_and_generation},
        {"FrameQueue byte watermark hysteresis", test_frame_queue_byte_watermark_hysteresis},
        {"AudioQueue duration watermark hysteresis", test_audio_queue_duration_watermark_hysteresis},
        {"media queue null inputs and packet generation", test_media_queue_null_inputs_and_packet_generation}
    };

    return miniav::test::run_test_cases("queue contract", tests);
}
