#include "Audio/DummyAudioOutput.h"
#include "Pipeline/MediaPipeline.h"
#include "Video/VideoOutput.h"

#include <iostream>
#include <memory>

namespace {

class HeadlessVideoOutput final : public VideoOutput {
  public:
    bool open(int width, int height) override {
        return width > 0 && height > 0;
    }

    bool render(const AVFrame&) override {
        return true;
    }

    void close() override {}
};

} // namespace

int main(int argc, char* argv[]) {
    if (argc != 2) {
        std::cerr << "usage: corrupt_media_test <corrupt-media>\n";
        return 2;
    }

    MediaPipeline pipeline(std::make_unique<DummyAudioOutput>(),
                           std::make_unique<HeadlessVideoOutput>());

    if (!pipeline.open(argv[1])) {
        std::cerr << "corrupt fixture was not container-readable\n";
        return 1;
    }

    if (!pipeline.prepare_decoder() || !pipeline.start()) {
        std::cerr << "corrupt fixture did not reach runtime decoding\n";
        return 1;
    }

    if (pipeline.wait()) {
        std::cerr << "corrupt payload unexpectedly completed successfully\n";
        return 1;
    }

    if (pipeline.state() != PlayerState::Error ||
        pipeline.exit_reason() != PipelineExitReason::Error || pipeline.error_message().empty()) {
        std::cerr << "runtime decoder error was not preserved\n";
        return 1;
    }

    std::cout << "corrupt media produced expected error: " << pipeline.error_message() << '\n';

    return 0;
}
