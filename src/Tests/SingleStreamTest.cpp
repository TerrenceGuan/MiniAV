#include "Pipeline/MediaPipeline.h"
#include "Tests/Support/TestOutputs.h"

#include <iostream>
#include <memory>
#include <string>

namespace {

bool run_case(const std::string& path, bool expect_audio, bool expect_video, const char* name) {
    auto audio_output = std::make_unique<miniav::test::TestAudioOutput>();
    auto video_output = std::make_unique<miniav::test::TestVideoOutput>();

    miniav::test::TestAudioOutput* const audio_observer = audio_output.get();
    miniav::test::TestVideoOutput* const video_observer = video_output.get();

    MediaPipeline pipeline(std::move(audio_output), std::move(video_output));

    if (!pipeline.start(path) || !pipeline.wait()) {
        std::cerr << name << ": pipeline failed: " << pipeline.error_message() << '\n';
        return false;
    }

    if (pipeline.state() != PlayerState::Completed ||
        pipeline.exit_reason() != PipelineExitReason::Completed) {
        std::cerr << name << ": pipeline did not complete\n";
        return false;
    }

    const bool audio_opened = audio_observer->open_count() > 0;
    const bool video_opened = video_observer->open_count() > 0;

    if (audio_opened != expect_audio || video_opened != expect_video) {
        std::cerr << name << ": unexpected active outputs; audio=" << audio_opened
                  << ", video=" << video_opened << '\n';
        return false;
    }

    if (expect_video && video_observer->render_count() == 0) {
        std::cerr << name << ": no video frame was rendered\n";
        return false;
    }

    const MediaInfo info = pipeline.media_info();

    if (info.has_audio != expect_audio || info.has_video != expect_video) {
        std::cerr << name << ": incorrect stream metadata flags\n";
        return false;
    }

    if (expect_audio &&
        (info.audio_codec.empty() || info.audio_sample_rate <= 0 ||
         info.audio_channels <= 0)) {
        std::cerr << name << ": incomplete audio metadata\n";
        return false;
    }

    if (expect_video &&
        (info.video_codec.empty() || info.video_width <= 0 ||
         info.video_height <= 0)) {
        std::cerr << name << ": incomplete video metadata\n";
        return false;
    }

    return true;
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc != 3) {
        std::cerr << "usage: single_stream_test <audio-only> <video-only>\n";
        return 2;
    }

    if (!run_case(argv[1], true, false, "audio-only") ||
        !run_case(argv[2], false, true, "video-only")) {
        return 1;
    }

    std::cout << "single-stream playback checks passed\n";
    return 0;
}
