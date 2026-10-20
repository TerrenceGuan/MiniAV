#pragma once

#include "Pipeline/MediaPipeline.h"
#include "Tests/Support/TestOutputs.h"

#include <memory>

namespace miniav::test
{

inline MediaPipeline make_test_pipeline()
{
    return MediaPipeline(
        std::make_unique<TestAudioOutput>(),
        std::make_unique<TestVideoOutput>());
}

inline std::unique_ptr<MediaPipeline> make_test_pipeline_ptr()
{
    return std::make_unique<MediaPipeline>(
        std::make_unique<TestAudioOutput>(),
        std::make_unique<TestVideoOutput>());
}

inline auto make_test_pipeline_factory()
{
    return []()
    {
        return make_test_pipeline_ptr();
    };
}

} // namespace miniav::test
