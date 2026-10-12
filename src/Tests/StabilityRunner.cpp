#define SDL_MAIN_HANDLED
#include "Audio/SdlAudioOutput.h"
#include "Pipeline/MediaPipeline.h"
#include "Player/PlayerController.h"
#include "Video/VideoOutput.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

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

struct DiagnosticTotals {
    int sessions = 0;
    std::size_t max_sum_queue_peak_bytes = 0;
    std::size_t max_video_packet_peak_bytes = 0;
    std::size_t max_audio_packet_peak_bytes = 0;
    std::size_t max_video_frame_peak_bytes = 0;
    std::size_t max_audio_pcm_peak_bytes = 0;
    std::size_t max_video_dropped_frames = 0;
    double max_join_seconds = 0.0;
    double max_stop_seconds = 0.0;
    double max_video_wait_seconds = 0.0;
};

std::string json_escape(const std::string& value) {
    std::ostringstream result;

    for (const unsigned char character : value) {
        switch (character) {
        case '"': result << "\\\""; break;
        case '\\': result << "\\\\"; break;
        case '\b': result << "\\b"; break;
        case '\f': result << "\\f"; break;
        case '\n': result << "\\n"; break;
        case '\r': result << "\\r"; break;
        case '\t': result << "\\t"; break;
        default:
            if (character < 0x20) {
                result << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                       << static_cast<int>(character) << std::dec << std::setfill(' ');
            } else {
                result << character;
            }
        }
    }

    return result.str();
}

void observe_metrics(DiagnosticTotals& totals,
                     const PipelineMetricsSnapshot& metrics,
                     double stop_seconds) {
    ++totals.sessions;
    totals.max_sum_queue_peak_bytes =
        std::max(totals.max_sum_queue_peak_bytes, metrics.sum_of_queue_peak_bytes);
    totals.max_video_packet_peak_bytes =
        std::max(totals.max_video_packet_peak_bytes, metrics.video_packets.peak_bytes);
    totals.max_audio_packet_peak_bytes =
        std::max(totals.max_audio_packet_peak_bytes, metrics.audio_packets.peak_bytes);
    totals.max_video_frame_peak_bytes =
        std::max(totals.max_video_frame_peak_bytes, metrics.video_frames.peak_bytes);
    totals.max_audio_pcm_peak_bytes =
        std::max(totals.max_audio_pcm_peak_bytes, metrics.audio_pcm.peak_bytes);
    totals.max_video_dropped_frames =
        std::max(totals.max_video_dropped_frames, metrics.video_dropped_frames);
    totals.max_join_seconds = std::max(totals.max_join_seconds, metrics.max_join_seconds);
    totals.max_stop_seconds = std::max(totals.max_stop_seconds, stop_seconds);
    totals.max_video_wait_seconds =
        std::max(totals.max_video_wait_seconds, metrics.video_total_wait_seconds);
}

void emit_session(int cycle,
                  int session,
                  const std::string& phase,
                  const std::string& scenario,
                  const std::string& media_path,
                  double elapsed_seconds,
                  double stop_seconds,
                  const PipelineMetricsSnapshot& metrics,
                  std::size_t rendered_frames) {
    std::cout << std::setprecision(9)
              << "DIAGNOSTIC cycle=" << cycle << " session=" << session
              << " phase=" << phase << " scenario=" << scenario
              << " elapsedSeconds=" << elapsed_seconds
              << " stopSeconds=" << stop_seconds
              << " sumQueuePeaksBytes=" << metrics.sum_of_queue_peak_bytes
              << " videoDropped=" << metrics.video_dropped_frames
              << " videoPeakConsecutiveDrops=" << metrics.video_peak_consecutive_drops
              << " videoWaitSeconds=" << metrics.video_total_wait_seconds
              << " maxJoinSeconds=" << metrics.max_join_seconds
              << " renderedFrames=" << rendered_frames << '\n';

    std::cout << "DIAGNOSTIC_JSON {"
              << "\"type\":\"session\""
              << ",\"cycle\":" << cycle
              << ",\"session\":" << session
              << ",\"phase\":\"" << json_escape(phase) << "\""
              << ",\"scenario\":\"" << json_escape(scenario) << "\""
              << ",\"media\":\"" << json_escape(media_path) << "\""
              << ",\"elapsedSeconds\":" << elapsed_seconds
              << ",\"stopSeconds\":" << stop_seconds
              << ",\"totalCurrentQueueBytes\":" << metrics.total_current_queue_bytes
              << ",\"sumQueuePeaksBytes\":" << metrics.sum_of_queue_peak_bytes
              << ",\"videoPacketPeakBytes\":" << metrics.video_packets.peak_bytes
              << ",\"audioPacketPeakBytes\":" << metrics.audio_packets.peak_bytes
              << ",\"videoFramePeakBytes\":" << metrics.video_frames.peak_bytes
              << ",\"audioPcmPeakBytes\":" << metrics.audio_pcm.peak_bytes
              << ",\"audioPcmPeakDurationSeconds\":"
              << metrics.audio_pcm.peak_duration_seconds
              << ",\"videoDroppedFrames\":" << metrics.video_dropped_frames
              << ",\"videoPeakConsecutiveDrops\":"
              << metrics.video_peak_consecutive_drops
              << ",\"videoWaitSeconds\":" << metrics.video_total_wait_seconds
              << ",\"videoWorstLateSeconds\":" << metrics.video_worst_late_seconds
              << ",\"maxJoinSeconds\":" << metrics.max_join_seconds
              << ",\"renderedFrames\":" << rendered_frames << "}\n";
}

bool finish_direct_scenario(MediaPipeline& pipeline,
                            const std::string& scenario,
                            std::chrono::milliseconds hold_duration,
                            double& stop_seconds) {
    if (scenario == "eof") {
        return pipeline.wait();
    }

    std::this_thread::sleep_for(hold_duration);

    if (scenario == "pause-stop") {
        if (!pipeline.pause()) {
            return false;
        }

        std::this_thread::sleep_for(hold_duration);
    } else if (scenario == "seek-stop") {
        if (!pipeline.seek(5.0)) {
            return false;
        }

        std::this_thread::sleep_for(hold_duration);
    } else if (scenario != "stop") {
        return false;
    }

    const auto stop_start = std::chrono::steady_clock::now();
    const bool result = pipeline.stop();
    stop_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - stop_start).count();
    return result;
}

bool run_direct_session(const std::string& media_path,
                        const std::string& scenario,
                        std::chrono::milliseconds hold_duration,
                        int cycle,
                        int session,
                        DiagnosticTotals& totals) {
    auto video_output = std::make_unique<HeadlessVideoOutput>();
    HeadlessVideoOutput* const video_observer = video_output.get();
    MediaPipeline pipeline(std::make_unique<SdlAudioOutput>(), std::move(video_output));

    const auto session_start = std::chrono::steady_clock::now();
    double stop_seconds = 0.0;

    if (!pipeline.open(media_path) || !pipeline.prepare_decoder() || !pipeline.start() ||
        !finish_direct_scenario(pipeline, scenario, hold_duration, stop_seconds)) {
        std::cerr << "cycle " << cycle << " failed: " << pipeline.error_message() << '\n';
        return false;
    }

    const PlayerState expected_state =
        scenario == "eof" ? PlayerState::Completed : PlayerState::Stopped;

    if (pipeline.state() != expected_state) {
        std::cerr << "cycle " << cycle << " ended in an unexpected state\n";
        return false;
    }

    const PipelineMetricsSnapshot metrics = pipeline.metrics_snapshot();
    const double elapsed_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - session_start).count();

    observe_metrics(totals, metrics, stop_seconds);
    emit_session(cycle,
                 session,
                 "single",
                 scenario,
                 media_path,
                 elapsed_seconds,
                 stop_seconds,
                 metrics,
                 video_observer->render_count);
    return true;
}

bool run_reopen_cycles(const std::string& primary_media,
                       const std::string& secondary_media,
                       int cycles,
                       std::chrono::milliseconds hold_duration,
                       DiagnosticTotals& totals) {
    int session = 0;

    for (int cycle = 1; cycle <= cycles; ++cycle) {
        {
            MediaPipeline* pipeline_observer = nullptr;
            HeadlessVideoOutput* video_observer = nullptr;

            PlayerController controller([&pipeline_observer, &video_observer]() {
                auto video_output = std::make_unique<HeadlessVideoOutput>();
                video_observer = video_output.get();

                auto pipeline = std::make_unique<MediaPipeline>(
                    std::make_unique<SdlAudioOutput>(), std::move(video_output));
                pipeline_observer = pipeline.get();
                return pipeline;
            });

            const std::string* media_paths[] = {&primary_media, &secondary_media};
            const char* phases[] = {"A", "B"};

            for (int phase_index = 0; phase_index < 2; ++phase_index) {
                ++session;
                const std::string& media_path = *media_paths[phase_index];
                const auto session_start = std::chrono::steady_clock::now();

                if (!controller.open(media_path)) {
                    std::cerr << "cycle " << cycle << " phase " << phases[phase_index]
                              << " failed to open: " << controller.snapshot().error_message
                              << '\n';
                    return false;
                }

                std::this_thread::sleep_for(hold_duration);

                const auto stop_start = std::chrono::steady_clock::now();
                const bool stopped = controller.stop();
                const double stop_seconds =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - stop_start)
                        .count();

                if (!stopped || pipeline_observer == nullptr || video_observer == nullptr) {
                    std::cerr << "cycle " << cycle << " phase " << phases[phase_index]
                              << " failed to stop: " << controller.snapshot().error_message
                              << '\n';
                    return false;
                }

                const PlayerSnapshot snapshot = controller.snapshot();

                if (snapshot.state != PlayerState::Stopped &&
                    snapshot.state != PlayerState::Completed) {
                    std::cerr << "cycle " << cycle << " phase " << phases[phase_index]
                              << " ended in an unexpected state\n";
                    return false;
                }

                const PipelineMetricsSnapshot metrics = pipeline_observer->metrics_snapshot();
                const double elapsed_seconds =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - session_start)
                        .count();

                observe_metrics(totals, metrics, stop_seconds);
                emit_session(cycle,
                             session,
                             phases[phase_index],
                             "reopen",
                             media_path,
                             elapsed_seconds,
                             stop_seconds,
                             metrics,
                             video_observer->render_count);
            }
        }

        // Exercise full Controller/Pipeline destruction on every cycle and
        // leave a short observation window for process-level resource sampling.
        std::this_thread::sleep_for(hold_duration);
    }

    return true;
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc < 4 || argc > 6) {
        std::cerr << "usage: miniav_stability <media> <iterations> "
                     "<eof|stop|pause-stop|seek-stop|reopen> "
                     "[secondary-media] [hold-milliseconds]\n";
        return 2;
    }

    int iterations = 0;
    int hold_milliseconds = 100;

    try {
        iterations = std::stoi(argv[2]);

        if (argc == 6) {
            hold_milliseconds = std::stoi(argv[5]);
        }
    } catch (const std::exception&) {
        std::cerr << "iterations and hold-milliseconds must be positive integers\n";
        return 2;
    }

    if (iterations <= 0 || hold_milliseconds <= 0 || hold_milliseconds > 60000) {
        std::cerr << "iterations must be positive and hold-milliseconds must be in [1, 60000]\n";
        return 2;
    }

    const std::string media_path = argv[1];
    const std::string scenario = argv[3];
    const std::string secondary_media_path = argc >= 5 ? argv[4] : media_path;

    if (scenario != "eof" && scenario != "stop" && scenario != "pause-stop" &&
        scenario != "seek-stop" && scenario != "reopen") {
        std::cerr << "unknown scenario: " << scenario << '\n';
        return 2;
    }

    const auto suite_start = std::chrono::steady_clock::now();
    const auto hold_duration = std::chrono::milliseconds(hold_milliseconds);
    DiagnosticTotals totals;

    if (scenario == "reopen") {
        if (!run_reopen_cycles(media_path,
                               secondary_media_path,
                               iterations,
                               hold_duration,
                               totals)) {
            return 1;
        }
    } else {
        for (int iteration = 1; iteration <= iterations; ++iteration) {
            if (!run_direct_session(media_path,
                                    scenario,
                                    hold_duration,
                                    iteration,
                                    iteration,
                                    totals)) {
                return 1;
            }
        }
    }

    const double suite_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - suite_start).count();

    std::cout << "DIAGNOSTIC_SUMMARY iterations=" << iterations
              << " sessions=" << totals.sessions << " scenario=" << scenario
              << " elapsedSeconds=" << suite_seconds
              << " maxSumQueuePeaksBytes=" << totals.max_sum_queue_peak_bytes
              << " maxVideoDropped=" << totals.max_video_dropped_frames
              << " maxVideoWaitSeconds=" << totals.max_video_wait_seconds
              << " maxJoinSeconds=" << totals.max_join_seconds
              << " maxStopSeconds=" << totals.max_stop_seconds << '\n';

    std::cout << "DIAGNOSTIC_SUMMARY_JSON {"
              << "\"type\":\"summary\""
              << ",\"iterations\":" << iterations
              << ",\"sessions\":" << totals.sessions
              << ",\"scenario\":\"" << json_escape(scenario) << "\""
              << ",\"elapsedSeconds\":" << suite_seconds
              << ",\"maxSumQueuePeaksBytes\":" << totals.max_sum_queue_peak_bytes
              << ",\"maxVideoPacketPeakBytes\":"
              << totals.max_video_packet_peak_bytes
              << ",\"maxAudioPacketPeakBytes\":"
              << totals.max_audio_packet_peak_bytes
              << ",\"maxVideoFramePeakBytes\":"
              << totals.max_video_frame_peak_bytes
              << ",\"maxAudioPcmPeakBytes\":" << totals.max_audio_pcm_peak_bytes
              << ",\"maxVideoDroppedFrames\":" << totals.max_video_dropped_frames
              << ",\"maxVideoWaitSeconds\":" << totals.max_video_wait_seconds
              << ",\"maxJoinSeconds\":" << totals.max_join_seconds
              << ",\"maxStopSeconds\":" << totals.max_stop_seconds << "}\n";

    return 0;
}
