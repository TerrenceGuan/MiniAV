#include "Pipeline/MediaPipeline.h"
#include "Tests/Support/TestOutputs.h"

#include <iostream>
#include <memory>

int main(int argc, char* argv[]) {
    if (argc != 2) {
        std::cerr << "usage: corrupt_media_test <corrupt-media>\n";
        return 2;
    }

    MediaPipeline pipeline(
        std::make_unique<miniav::test::TestAudioOutput>(),
        std::make_unique<miniav::test::TestVideoOutput>());

    if (!pipeline.start(argv[1])) {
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
