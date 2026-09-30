
#include "Pipeline/PacketDispatcher.h"

#include <libavcodec/packet.h>

#include <chrono>
#include <future>
#include <iostream>

// ctest --test-dir build-windows-ucrt64 -R "^packet_backpressure$" --output-on-failure

namespace
{

AVPacketPtr make_test_packet(
    int stream_index,
    int packet_size)
{
    auto packet = make_packet();

    if(!packet)
    {
        return nullptr;
    }

    if(packet_size > 0)
    {
        if(av_new_packet(packet.get(), packet_size) < 0)
        {
            return nullptr;
        }
    }

    // av_new_packet() 完成初始化后再设置测试需要的 stream index。
    packet->stream_index = stream_index;

    return packet;
}

bool dispatch(
    PacketDispatcher& dispatcher,
    int stream_index,
    int packet_size)
{
    AVPacketPtr packet =
        make_test_packet(stream_index, packet_size);

    if(!packet)
    {
        return false;
    }

    dispatcher.on_packet(std::move(packet));

    return true;
}

bool pop_packet(PacketQueue& queue)
{
    AVPacketPtr packet;

    const QueuePopResult result =
        queue.pop(packet);

    return result == QueuePopResult::Item &&
           packet != nullptr;
}

bool test_packet_byte_accounting()
{
    PacketQueue queue(
        100,
        1000,
        500);

    auto packet1 = make_test_packet(0, 200);
    auto packet2 = make_test_packet(0, 300);

    if(!packet1 || !packet2)
    {
        std::cerr
            << "packet byte accounting: failed to create packets\n";
        return false;
    }

    if(queue.push(std::move(packet1)) !=
       QueuePushResult::Pushed)
    {
        std::cerr
            << "packet byte accounting: first push failed\n";
        return false;
    }

    if(queue.push(std::move(packet2)) !=
       QueuePushResult::Pushed)
    {
        std::cerr
            << "packet byte accounting: second push failed\n";
        return false;
    }

    if(queue.size() != 2)
    {
        std::cerr
            << "packet byte accounting: unexpected packet count\n";
        return false;
    }

    if(queue.buffered_bytes() != 500)
    {
        std::cerr
            << "packet byte accounting: expected 500 bytes, got "
            << queue.buffered_bytes()
            << '\n';
        return false;
    }

    AVPacketPtr consumed;

    if(queue.pop(consumed) != QueuePopResult::Item ||
       !consumed)
    {
        std::cerr
            << "packet byte accounting: pop failed\n";
        return false;
    }

    if(queue.buffered_bytes() != 300)
    {
        std::cerr
            << "packet byte accounting: expected 300 bytes after pop, got "
            << queue.buffered_bytes()
            << '\n';
        return false;
    }

    return true;
}

bool test_clear_resets_byte_accounting()
{
    PacketQueue queue(
        100,
        1000,
        500);

    auto packet1 = make_test_packet(0, 250);
    auto packet2 = make_test_packet(0, 350);

    if(!packet1 || !packet2)
    {
        std::cerr
            << "clear resets bytes: failed to create packets\n";
        return false;
    }

    if(queue.push(std::move(packet1)) !=
           QueuePushResult::Pushed ||
       queue.push(std::move(packet2)) !=
           QueuePushResult::Pushed)
    {
        std::cerr
            << "clear resets bytes: push failed\n";
        return false;
    }

    if(queue.buffered_bytes() != 600)
    {
        std::cerr
            << "clear resets bytes: unexpected byte count before clear\n";
        return false;
    }

    queue.clear();

    if(!queue.empty())
    {
        std::cerr
            << "clear resets bytes: queue not empty\n";
        return false;
    }

    if(queue.buffered_bytes() != 0)
    {
        std::cerr
            << "clear resets bytes: byte count not reset\n";
        return false;
    }

    return true;
}

bool test_cancel_resets_byte_accounting()
{
    PacketQueue queue(
        100,
        1000,
        500);

    auto packet = make_test_packet(0, 400);

    if(!packet)
    {
        std::cerr
            << "cancel resets bytes: failed to create packet\n";
        return false;
    }

    if(queue.push(std::move(packet)) !=
       QueuePushResult::Pushed)
    {
        std::cerr
            << "cancel resets bytes: push failed\n";
        return false;
    }

    queue.cancel();

    if(queue.buffered_bytes() != 0)
    {
        std::cerr
            << "cancel resets bytes: byte count not reset\n";
        return false;
    }

    AVPacketPtr consumed;

    if(queue.pop(consumed) !=
       QueuePopResult::Cancelled)
    {
        std::cerr
            << "cancel resets bytes: pop did not report cancelled\n";
        return false;
    }

    if(consumed)
    {
        std::cerr
            << "cancel resets bytes: stale packet returned\n";
        return false;
    }

    return true;
}

bool test_finish_drains_existing_packets()
{
    PacketQueue queue(
        100,
        1000,
        500);

    auto packet = make_test_packet(0, 300);

    if(!packet)
    {
        std::cerr
            << "finish drains: failed to create packet\n";
        return false;
    }

    if(queue.push(std::move(packet)) !=
       QueuePushResult::Pushed)
    {
        std::cerr
            << "finish drains: push failed\n";
        return false;
    }

    queue.finish();

    AVPacketPtr consumed;

    if(queue.pop(consumed) != QueuePopResult::Item ||
       !consumed)
    {
        std::cerr
            << "finish drains: queued packet was not drained\n";
        return false;
    }

    if(queue.buffered_bytes() != 0)
    {
        std::cerr
            << "finish drains: bytes not reduced after draining\n";
        return false;
    }

    AVPacketPtr drained_packet;

    if(queue.pop(drained_packet) !=
       QueuePopResult::Drained)
    {
        std::cerr
            << "finish drains: queue did not report drained\n";
        return false;
    }

    return true;
}

bool test_byte_watermarks()
{
    PacketQueue queue(
        100,
        400,
        200);

    auto packet1 = make_test_packet(0, 250);
    auto packet2 = make_test_packet(0, 200);

    if(!packet1 || !packet2)
    {
        std::cerr
            << "byte watermarks: failed to create packets\n";
        return false;
    }

    if(queue.push(std::move(packet1)) !=
       QueuePushResult::Pushed)
    {
        std::cerr
            << "byte watermarks: first push failed\n";
        return false;
    }

    if(queue.reached_high_watermark())
    {
        std::cerr
            << "byte watermarks: high watermark reached too early\n";
        return false;
    }

    if(queue.push(std::move(packet2)) !=
       QueuePushResult::Pushed)
    {
        std::cerr
            << "byte watermarks: second push failed\n";
        return false;
    }

    if(!queue.reached_high_watermark())
    {
        std::cerr
            << "byte watermarks: high watermark not detected\n";
        return false;
    }

    if(!pop_packet(queue))
    {
        std::cerr
            << "byte watermarks: failed to pop first packet\n";
        return false;
    }

    if(!queue.below_low_watermark())
    {
        std::cerr
            << "byte watermarks: low watermark not detected\n";
        return false;
    }

    return true;
}

bool test_item_limit_remains_as_fallback()
{
    PacketQueue queue(
        2,
        100000,
        50000);

    auto packet1 = make_test_packet(0, 1);
    auto packet2 = make_test_packet(0, 1);

    if(!packet1 || !packet2)
    {
        std::cerr
            << "item fallback: failed to create packets\n";
        return false;
    }

    if(queue.push(std::move(packet1)) !=
           QueuePushResult::Pushed ||
       queue.push(std::move(packet2)) !=
           QueuePushResult::Pushed)
    {
        std::cerr
            << "item fallback: push failed\n";
        return false;
    }

    if(!queue.reached_item_soft_limit())
    {
        std::cerr
            << "item fallback: item limit not detected\n";
        return false;
    }

    if(queue.reached_high_watermark())
    {
        std::cerr
            << "item fallback: byte high watermark unexpectedly reached\n";
        return false;
    }

    return true;
}

bool test_item_fallback_holds_backpressure()
{
    using namespace std::chrono_literals;

    PacketQueue video_queue(
        2,
        100000,
        50000);

    PacketQueue audio_queue(
        2,
        100000,
        50000);

    PacketDispatcher dispatcher(
        &video_queue,
        &audio_queue,
        1000000,
        500000);

    dispatcher.set_stream_index(0, 1);

    if(!dispatch(dispatcher, 0, 1) ||
       !dispatch(dispatcher, 0, 1) ||
       !dispatch(dispatcher, 1, 1) ||
       !dispatch(dispatcher, 1, 1))
    {
        std::cerr
            << "item fallback hold: failed to prepare queues\n";
        return false;
    }

    if(!video_queue.reached_item_soft_limit() ||
       !audio_queue.reached_item_soft_limit())
    {
        std::cerr
            << "item fallback hold: item limits were not reached\n";
        return false;
    }

    if(video_queue.reached_high_watermark() ||
       audio_queue.reached_high_watermark())
    {
        std::cerr
            << "item fallback hold: byte high watermark reached unexpectedly\n";
        return false;
    }

    auto blocked_dispatch =
        std::async(
            std::launch::async,
            [&dispatcher]()
            {
                return dispatch(
                    dispatcher,
                    0,
                    1);
            });

    // item high 已达到，因此必须保持 backpressure。
    if(blocked_dispatch.wait_for(50ms) !=
       std::future_status::timeout)
    {
        blocked_dispatch.get();

        std::cerr
            << "item fallback hold: "
               "backpressure was released immediately "
               "while item limits were still reached\n";

        return false;
    }

    // max_items = 2，因此 item low = 1。
    //
    // 先只消费 Video 一个 packet：
    //
    // video items = 1
    // audio items = 2
    //
    // Audio 还没有下降到 item low，
    // 所以 backpressure 仍然不能解除。
    if(!pop_packet(video_queue))
    {
        dispatcher.request_stop();

        std::cerr
            << "item fallback hold: "
               "failed to pop video packet\n";

        return false;
    }

    if(blocked_dispatch.wait_for(50ms) !=
       std::future_status::timeout)
    {
        dispatcher.request_stop();

        std::cerr
            << "item fallback hold: "
               "released before all streams reached item low\n";

        return false;
    }

    // 再消费 Audio 一个 packet。
    //
    // video items = 1
    // audio items = 1
    //
    // 两条流都已经达到 item low，
    // byte/global low 也始终满足，
    // 因此现在应该解除 backpressure。
    if(!pop_packet(audio_queue))
    {
        dispatcher.request_stop();

        std::cerr
            << "item fallback hold: "
               "failed to pop audio packet\n";

        return false;
    }

    if(blocked_dispatch.wait_for(1s) !=
       std::future_status::ready)
    {
        dispatcher.request_stop();

        std::cerr
            << "item fallback hold: "
               "item low watermarks did not release backpressure\n";

        return false;
    }

    if(!blocked_dispatch.get())
    {
        std::cerr
            << "item fallback hold: "
               "dispatch failed after item low release\n";

        return false;
    }

    return true;
}

bool test_single_stream_high_does_not_immediately_block()
{
    constexpr std::size_t kVideoHigh = 400;
    constexpr std::size_t kVideoLow = 200;

    constexpr std::size_t kAudioHigh = 200;
    constexpr std::size_t kAudioLow = 100;

    constexpr std::size_t kGlobalHigh = 2000;
    constexpr std::size_t kGlobalLow = 1000;

    PacketQueue video_queue(
        100,
        kVideoHigh,
        kVideoLow);

    PacketQueue audio_queue(
        100,
        kAudioHigh,
        kAudioLow);

    PacketDispatcher dispatcher(
        &video_queue,
        &audio_queue,
        kGlobalHigh,
        kGlobalLow);

    dispatcher.set_stream_index(0, 1);

    if(!dispatch(dispatcher, 0, 250) ||
       !dispatch(dispatcher, 0, 250) ||
       !dispatch(dispatcher, 0, 250))
    {
        std::cerr
            << "single stream high: dispatch failed\n";
        return false;
    }

    if(video_queue.buffered_bytes() != 750)
    {
        std::cerr
            << "single stream high: unexpected video byte count\n";
        return false;
    }

    if(audio_queue.buffered_bytes() != 0)
    {
        std::cerr
            << "single stream high: audio queue unexpectedly changed\n";
        return false;
    }

    return true;
}

bool test_combined_high_watermark_enters_backpressure()
{
    using namespace std::chrono_literals;

    PacketQueue video_queue(
        100,
        400,
        200);

    PacketQueue audio_queue(
        100,
        200,
        100);

    PacketDispatcher dispatcher(
        &video_queue,
        &audio_queue,
        2000,
        1000);

    dispatcher.set_stream_index(0, 1);

    if(!dispatch(dispatcher, 0, 250) ||
       !dispatch(dispatcher, 0, 250))
    {
        std::cerr
            << "combined high: failed to fill video queue\n";
        return false;
    }

    if(!dispatch(dispatcher, 1, 120) ||
       !dispatch(dispatcher, 1, 120))
    {
        std::cerr
            << "combined high: failed to fill audio queue\n";
        return false;
    }

    auto blocked_dispatch =
        std::async(
            std::launch::async,
            [&dispatcher]()
            {
                return dispatch(
                    dispatcher,
                    0,
                    50);
            });

    if(blocked_dispatch.wait_for(50ms) !=
       std::future_status::timeout)
    {
        std::cerr
            << "combined high: backpressure did not engage\n";
        return false;
    }

    dispatcher.request_stop();

    if(blocked_dispatch.wait_for(1s) !=
       std::future_status::ready)
    {
        std::cerr
            << "combined high: stop did not release wait\n";
        return false;
    }

    blocked_dispatch.get();

    return true;
}

bool test_hysteresis_requires_low_watermarks()
{
    using namespace std::chrono_literals;

    constexpr std::size_t kVideoLow = 200;
    constexpr std::size_t kAudioLow = 100;

    PacketQueue video_queue(
        100,
        400,
        kVideoLow);

    PacketQueue audio_queue(
        100,
        200,
        kAudioLow);

    PacketDispatcher dispatcher(
        &video_queue,
        &audio_queue,
        2000,
        1000);

    dispatcher.set_stream_index(0, 1);

    if(!dispatch(dispatcher, 0, 250) ||
       !dispatch(dispatcher, 0, 250) ||
       !dispatch(dispatcher, 1, 120) ||
       !dispatch(dispatcher, 1, 120))
    {
        std::cerr
            << "hysteresis: failed to prepare queues\n";
        return false;
    }

    auto blocked_dispatch =
        std::async(
            std::launch::async,
            [&dispatcher]()
            {
                return dispatch(
                    dispatcher,
                    0,
                    50);
            });

    if(blocked_dispatch.wait_for(50ms) !=
       std::future_status::timeout)
    {
        std::cerr
            << "hysteresis: backpressure did not engage\n";
        return false;
    }

    if(!pop_packet(audio_queue))
    {
        dispatcher.request_stop();

        std::cerr
            << "hysteresis: failed to pop first audio packet\n";
        return false;
    }

    if(blocked_dispatch.wait_for(50ms) !=
       std::future_status::timeout)
    {
        dispatcher.request_stop();

        std::cerr
            << "hysteresis: released before audio low watermark\n";
        return false;
    }

    if(!pop_packet(audio_queue))
    {
        dispatcher.request_stop();

        std::cerr
            << "hysteresis: failed to pop second audio packet\n";
        return false;
    }

    if(blocked_dispatch.wait_for(50ms) !=
       std::future_status::timeout)
    {
        dispatcher.request_stop();

        std::cerr
            << "hysteresis: released while video remained above low watermark\n";
        return false;
    }

    while(video_queue.buffered_bytes() >
          kVideoLow)
    {
        if(!pop_packet(video_queue))
        {
            dispatcher.request_stop();

            std::cerr
                << "hysteresis: failed to drain video queue\n";
            return false;
        }
    }

    if(blocked_dispatch.wait_for(1s) !=
       std::future_status::ready)
    {
        dispatcher.request_stop();

        std::cerr
            << "hysteresis: low watermarks did not release backpressure\n";
        return false;
    }

    if(!blocked_dispatch.get())
    {
        std::cerr
            << "hysteresis: dispatch failed after release\n";
        return false;
    }

    return true;
}

bool test_global_high_watermark_enters_backpressure()
{
    using namespace std::chrono_literals;

    PacketQueue video_queue(
        100,
        5000,
        1000);

    PacketQueue audio_queue(
        100,
        5000,
        1000);

    PacketDispatcher dispatcher(
        &video_queue,
        &audio_queue,
        600,
        200);

    dispatcher.set_stream_index(0, 1);

    if(!dispatch(dispatcher, 0, 350) ||
       !dispatch(dispatcher, 1, 300))
    {
        std::cerr
            << "global high: failed to fill queues\n";
        return false;
    }

    if(video_queue.reached_high_watermark() ||
       audio_queue.reached_high_watermark())
    {
        std::cerr
            << "global high: per-stream high reached unexpectedly\n";
        return false;
    }

    auto blocked_dispatch =
        std::async(
            std::launch::async,
            [&dispatcher]()
            {
                return dispatch(
                    dispatcher,
                    0,
                    50);
            });

    if(blocked_dispatch.wait_for(50ms) !=
       std::future_status::timeout)
    {
        std::cerr
            << "global high: global budget did not engage backpressure\n";
        return false;
    }

    if(!pop_packet(video_queue) ||
       !pop_packet(audio_queue))
    {
        dispatcher.request_stop();

        std::cerr
            << "global high: failed to drain queues\n";
        return false;
    }

    if(blocked_dispatch.wait_for(1s) !=
       std::future_status::ready)
    {
        dispatcher.request_stop();

        std::cerr
            << "global high: low budget did not release backpressure\n";
        return false;
    }

    if(!blocked_dispatch.get())
    {
        std::cerr
            << "global high: dispatch failed after release\n";
        return false;
    }

    return true;
}

bool test_sparse_stream_starved_by_global_budget()
{
    using namespace std::chrono_literals;

    // 单流自己的 byte high 故意设置得很大，
    // 避免 per-stream high 参与测试。
    PacketQueue video_queue(
        100,
        5000,
        1000);

    PacketQueue audio_queue(
        100,
        5000,
        1000);

    // Global high 很小。
    //
    // 这样 Video 可以单独占满整个 global budget，
    // 而 AudioQueue 此时仍然完全为空。
    PacketDispatcher dispatcher(
        &video_queue,
        &audio_queue,
        600,
        200);

    dispatcher.set_stream_index(0, 1);

    // Video 单独积累到 700 bytes。
    //
    // 注意：
    // video per-stream high = 5000，所以没有达到单流 high；
    // global high = 600，所以已经超过全局预算。
    if(!dispatch(dispatcher, 0, 350) ||
       !dispatch(dispatcher, 0, 350))
    {
        std::cerr
            << "sparse stream starvation: "
               "failed to fill video queue\n";
        return false;
    }

    if(video_queue.reached_high_watermark())
    {
        std::cerr
            << "sparse stream starvation: "
               "video per-stream high reached unexpectedly\n";
        return false;
    }

    if(audio_queue.buffered_bytes() != 0)
    {
        std::cerr
            << "sparse stream starvation: "
               "audio queue was not empty before sparse packet\n";
        return false;
    }

    // 现在来一个很小的 Audio packet。
    //
    // 如果 global budget 不区分“是谁占满的”，
    // 这个 Audio packet 会在 wait_for_capacity() 中被阻塞，
    // 即使 AudioQueue 当前完全为空。
    auto sparse_audio_dispatch =
        std::async(
            std::launch::async,
            [&dispatcher]()
            {
                return dispatch(
                    dispatcher,
                    1,
                    1);
            });

    if(sparse_audio_dispatch.wait_for(50ms) ==
       std::future_status::timeout)
    {
        dispatcher.request_stop();

        if(sparse_audio_dispatch.wait_for(1s) !=
           std::future_status::ready)
        {
            std::cerr
                << "sparse stream starvation: "
                   "stop did not release blocked sparse packet\n";
            return false;
        }

        sparse_audio_dispatch.get();

        std::cerr
            << "sparse stream starvation: "
               "audio packet was blocked by video-only global pressure\n";

        return false;
    }

    if(!sparse_audio_dispatch.get())
    {
        std::cerr
            << "sparse stream starvation: "
               "audio dispatch failed\n";
        return false;
    }

    if(audio_queue.size() != 1 ||
       audio_queue.buffered_bytes() != 1)
    {
        std::cerr
            << "sparse stream starvation: "
               "audio packet did not enter the empty audio queue\n";
        return false;
    }

    return true;
}

bool test_dominant_stream_still_blocked_by_global_budget()
{
    using namespace std::chrono_literals;

    PacketQueue video_queue(
        100,
        5000,
        1000);

    PacketQueue audio_queue(
        100,
        5000,
        1000);

    PacketDispatcher dispatcher(
        &video_queue,
        &audio_queue,
        600,
        200);

    dispatcher.set_stream_index(0, 1);

    // Video 单独把 global budget 推到 high 以上。
    if(!dispatch(dispatcher, 0, 350) ||
       !dispatch(dispatcher, 0, 350))
    {
        std::cerr
            << "dominant stream block: failed to fill video queue\n";
        return false;
    }

    // 下一个仍然是 Video packet。
    // 它不属于 sparse-stream rescue：
    // VideoQueue 当前非空，因此必须继续被 global backpressure 阻塞。
    auto blocked_video_dispatch =
        std::async(
            std::launch::async,
            [&dispatcher]()
            {
                return dispatch(
                    dispatcher,
                    0,
                    1);
            });

    if(blocked_video_dispatch.wait_for(50ms) !=
       std::future_status::timeout)
    {
        std::cerr
            << "dominant stream block: "
               "video bypassed global backpressure unexpectedly\n";
        return false;
    }

    dispatcher.request_stop();

    if(blocked_video_dispatch.wait_for(1s) !=
       std::future_status::ready)
    {
        std::cerr
            << "dominant stream block: "
               "stop did not release blocked video packet\n";
        return false;
    }

    blocked_video_dispatch.get();

    return true;
}

bool test_stop_interrupts_backpressure()
{
    using namespace std::chrono_literals;

    PacketQueue video_queue(
        100,
        400,
        200);

    PacketQueue audio_queue(
        100,
        200,
        100);

    PacketDispatcher dispatcher(
        &video_queue,
        &audio_queue,
        2000,
        1000);

    dispatcher.set_stream_index(0, 1);

    if(!dispatch(dispatcher, 0, 500) ||
       !dispatch(dispatcher, 1, 250))
    {
        std::cerr
            << "stop interrupt: failed to prepare queues\n";
        return false;
    }

    auto blocked_dispatch =
        std::async(
            std::launch::async,
            [&dispatcher]()
            {
                return dispatch(
                    dispatcher,
                    0,
                    50);
            });

    if(blocked_dispatch.wait_for(50ms) !=
       std::future_status::timeout)
    {
        std::cerr
            << "stop interrupt: backpressure wait not entered\n";
        return false;
    }

    dispatcher.request_stop();

    if(blocked_dispatch.wait_for(1s) !=
       std::future_status::ready)
    {
        std::cerr
            << "stop interrupt: stop did not release backpressure\n";
        return false;
    }

    blocked_dispatch.get();

    return true;
}

bool test_interrupt_releases_backpressure()
{
    using namespace std::chrono_literals;

    PacketQueue video_queue(
        100,
        400,
        200);

    PacketQueue audio_queue(
        100,
        200,
        100);

    PacketDispatcher dispatcher(
        &video_queue,
        &audio_queue,
        2000,
        1000);

    dispatcher.set_stream_index(0, 1);

    if(!dispatch(dispatcher, 0, 500) ||
       !dispatch(dispatcher, 1, 250))
    {
        std::cerr
            << "interrupt: failed to prepare queues\n";
        return false;
    }

    const std::size_t video_bytes_before =
        video_queue.buffered_bytes();

    auto blocked_dispatch =
        std::async(
            std::launch::async,
            [&dispatcher]()
            {
                return dispatch(
                    dispatcher,
                    0,
                    50);
            });

    if(blocked_dispatch.wait_for(50ms) !=
       std::future_status::timeout)
    {
        std::cerr
            << "interrupt: backpressure wait not entered\n";
        return false;
    }

    dispatcher.request_interrupt();

    if(blocked_dispatch.wait_for(1s) !=
       std::future_status::ready)
    {
        dispatcher.request_stop();

        std::cerr
            << "interrupt: interrupt did not release backpressure\n";
        return false;
    }

    // dispatch() 本身只能表示测试 packet 是否成功创建并调用了
    // on_packet()，不能表示 packet 最终是否进入队列。
    blocked_dispatch.get();

    if(video_queue.buffered_bytes() !=
       video_bytes_before)
    {
        std::cerr
            << "interrupt: interrupted packet was unexpectedly queued\n";
        return false;
    }

    dispatcher.clear_interrupt();

    return true;
}

bool test_dispatcher_callback_lifetime()
{
    PacketQueue video_queue(
        100,
        400,
        200);

    PacketQueue audio_queue(
        100,
        200,
        100);

    {
        PacketDispatcher dispatcher(
            &video_queue,
            &audio_queue,
            2000,
            1000);

        dispatcher.set_stream_index(0, 1);
    }

    video_queue.clear();
    audio_queue.clear();

    return true;
}

}

int main()
{
    if(!test_packet_byte_accounting())
    {
        return 1;
    }

    if(!test_clear_resets_byte_accounting())
    {
        return 1;
    }

    if(!test_cancel_resets_byte_accounting())
    {
        return 1;
    }

    if(!test_finish_drains_existing_packets())
    {
        return 1;
    }

    if(!test_byte_watermarks())
    {
        return 1;
    }

    if(!test_item_limit_remains_as_fallback())
    {
        return 1;
    }

    if(!test_item_fallback_holds_backpressure())
    {
        return 1;
    }

    if(!test_single_stream_high_does_not_immediately_block())
    {
        return 1;
    }

    if(!test_combined_high_watermark_enters_backpressure())
    {
        return 1;
    }

    if(!test_hysteresis_requires_low_watermarks())
    {
        return 1;
    }

    if(!test_global_high_watermark_enters_backpressure())
    {
        return 1;
    }

    if(!test_sparse_stream_starved_by_global_budget())
    {
        return 1;
    }

    if(!test_dominant_stream_still_blocked_by_global_budget())
    {
        return 1;
    }

    if(!test_stop_interrupts_backpressure())
    {
        return 1;
    }

    if(!test_interrupt_releases_backpressure())
    {
        return 1;
    }

    if(!test_dispatcher_callback_lifetime())
    {
        return 1;
    }

    std::cout
        << "Packet backpressure tests passed\n";

    return 0;
}
