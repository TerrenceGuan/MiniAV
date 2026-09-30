#define SDL_MAIN_HANDLED
#include "Audio/SdlAudioOutput.h"
#include "Pipeline/MediaPipeline.h"
#include "Video/VideoOutput.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

using namespace std::chrono_literals;

class HeadlessVideoOutput final : public VideoOutput {
  public:
    bool open(int width, int height) override {
        if (width <= 0 || height <= 0) {
            return false;
        }

        ++open_count;
        return true;
    }

    bool render(const AVFrame&) override {
        ++render_count;
        return true;
    }

    void close() override {}

    std::size_t open_count = 0;
    std::size_t render_count = 0;
};

bool run_scenario(MediaPipeline& pipeline, const std::string& scenario) {
    if (scenario == "eof") {
        return pipeline.wait();
    }

    std::this_thread::sleep_for(100ms);

    if (scenario == "pause-stop") {
        if (!pipeline.pause()) {
            return false;
        }

        std::this_thread::sleep_for(100ms);
    } else if (scenario == "seek-stop") {
        if (!pipeline.seek(5.0)) {
            return false;
        }

        std::this_thread::sleep_for(100ms);
    } else if (scenario != "stop") {
        return false;
    }

    return pipeline.stop();
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc != 4) {
        std::cerr << "usage: miniav_stability <media> <iterations> "
                     "<eof|stop|pause-stop|seek-stop>\n";
        return 2;
    }

    int iterations = 0;

    try {
        iterations = std::stoi(argv[2]);
    } catch (const std::exception&) {
        std::cerr << "iterations must be a positive integer\n";
        return 2;
    }

    if (iterations <= 0) {
        std::cerr << "iterations must be a positive integer\n";
        return 2;
    }

    const std::string media_path = argv[1];
    const std::string scenario = argv[3];

    if (scenario != "eof" && scenario != "stop" && scenario != "pause-stop" &&
        scenario != "seek-stop") {
        std::cerr << "unknown scenario: " << scenario << '\n';
        return 2;
    }

    const auto suite_start = std::chrono::steady_clock::now();

    std::size_t max_sum_queue_peak_bytes = 0;
    std::size_t max_video_dropped_frames = 0;
    double max_join_seconds = 0.0;
    double max_video_wait_seconds = 0.0;

    for (int iteration = 1; iteration <= iterations; ++iteration) {
        auto video_output = std::make_unique<HeadlessVideoOutput>();
        HeadlessVideoOutput* const video_observer = video_output.get();

        MediaPipeline pipeline(std::make_unique<SdlAudioOutput>(), std::move(video_output));

        const auto iteration_start = std::chrono::steady_clock::now();

        if (!pipeline.open(media_path) || !pipeline.prepare_decoder() || !pipeline.start() ||
            !run_scenario(pipeline, scenario)) {
            std::cerr << "iteration " << iteration << " failed: " << pipeline.error_message()
                      << '\n';
            return 1;
        }

        const PlayerState expected_state =
            scenario == "eof" ? PlayerState::Completed : PlayerState::Stopped;

        if (pipeline.state() != expected_state) {
            std::cerr << "iteration " << iteration << " ended in an unexpected state\n";
            return 1;
        }

        const PipelineMetricsSnapshot metrics = pipeline.metrics_snapshot();

        max_sum_queue_peak_bytes =
            std::max(max_sum_queue_peak_bytes, metrics.sum_of_queue_peak_bytes);
        max_video_dropped_frames = std::max(max_video_dropped_frames, metrics.video_dropped_frames);
        max_join_seconds = std::max(max_join_seconds, metrics.max_join_seconds);
        max_video_wait_seconds = std::max(max_video_wait_seconds, metrics.video_total_wait_seconds);

        const double iteration_seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - iteration_start)
                .count();

        std::cout << "DIAGNOSTIC iteration=" << iteration << " scenario=" << scenario
                  << " elapsedSeconds=" << iteration_seconds
                  << " sumQueuePeaksBytes=" << metrics.sum_of_queue_peak_bytes
                  << " videoDropped=" << metrics.video_dropped_frames
                  << " videoPeakConsecutiveDrops=" << metrics.video_peak_consecutive_drops
                  << " videoWaitSeconds=" << metrics.video_total_wait_seconds
                  << " maxJoinSeconds=" << metrics.max_join_seconds
                  << " renderedFrames=" << video_observer->render_count << '\n';
    }

    const double suite_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - suite_start).count();

    std::cout << "DIAGNOSTIC_SUMMARY iterations=" << iterations << " scenario=" << scenario
              << " elapsedSeconds=" << suite_seconds
              << " maxSumQueuePeaksBytes=" << max_sum_queue_peak_bytes
              << " maxVideoDropped=" << max_video_dropped_frames
              << " maxVideoWaitSeconds=" << max_video_wait_seconds
              << " maxJoinSeconds=" << max_join_seconds << '\n';

    return 0;
}
