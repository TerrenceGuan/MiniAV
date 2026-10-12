#include "Audio/AudioOutput.h"
#include "Pipeline/MediaPipeline.h"
#include "Video/VideoOutput.h"

#include <cstdint>
#include <iostream>
#include <memory>
#include <string>

namespace {

class CountingAudioOutput final : public AudioOutput {
  public:
    void request_stop() override {}

    bool open(int sample_rate, int channels) override {
        if (sample_rate <= 0 || channels <= 0) {
            return false;
        }

        sample_rate_ = sample_rate;
        ++open_count;
        return true;
    }

    bool write(const AudioBuffer& buffer) override {
        total_samples_ += static_cast<std::uint64_t>(buffer.samples);
        return true;
    }

    double clock_seconds() const override {
        if (sample_rate_ <= 0) {
            return 0.0;
        }

        return static_cast<double>(total_samples_) / static_cast<double>(sample_rate_);
    }

    bool clock_started() const override {
        return total_samples_ > 0;
    }

    void close(AudioCloseMode) override {}

    void pause() override {}

    void resume() override {}

    void reset_for_seek() override {
        total_samples_ = 0;
    }

    int open_count = 0;


    bool set_volume(double volume) override
    {
        if(!std::isfinite(volume) ||
        volume < 0.0 ||
        volume > 1.0)
        {
            return false;
        }

        volume_ = volume;
        return true;
    }

    void set_muted(bool muted) override
    {
        muted_ = muted;
    }

    double volume() const override
    {
        return volume_;
    }

    bool muted() const override
    {
        return muted_;
    }

  private:
    int sample_rate_ = 0;
    std::uint64_t total_samples_ = 0;
    double volume_ = 1.0;
    bool muted_ = false;
};

class CountingVideoOutput final : public VideoOutput {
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

    int open_count = 0;
    int render_count = 0;
};

bool run_case(const std::string& path, bool expect_audio, bool expect_video, const char* name) {
    auto audio_output = std::make_unique<CountingAudioOutput>();
    auto video_output = std::make_unique<CountingVideoOutput>();

    CountingAudioOutput* const audio_observer = audio_output.get();
    CountingVideoOutput* const video_observer = video_output.get();

    MediaPipeline pipeline(std::move(audio_output), std::move(video_output));

    if (!pipeline.open(path) || !pipeline.prepare_decoder() || !pipeline.start() ||
        !pipeline.wait()) {
        std::cerr << name << ": pipeline failed: " << pipeline.error_message() << '\n';
        return false;
    }

    if (pipeline.state() != PlayerState::Completed ||
        pipeline.exit_reason() != PipelineExitReason::Completed) {
        std::cerr << name << ": pipeline did not complete\n";
        return false;
    }

    const bool audio_opened = audio_observer->open_count > 0;
    const bool video_opened = video_observer->open_count > 0;

    if (audio_opened != expect_audio || video_opened != expect_video) {
        std::cerr << name << ": unexpected active outputs; audio=" << audio_opened
                  << ", video=" << video_opened << '\n';
        return false;
    }

    if (expect_video && video_observer->render_count == 0) {
        std::cerr << name << ": no video frame was rendered\n";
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
