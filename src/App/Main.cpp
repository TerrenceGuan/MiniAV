#include "Common/Logger.h"
#include "Pipeline/MediaPipeline.h"

#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>

namespace
{

    enum class ExitCode
    {
        Success = 0,

        // 参数数量错误、未知选项等 CLI 使用错误。
        UsageError = 2,

        // 输入路径不存在或无法检查。
        InputError = 3,

        // FFmpeg 无法打开输入媒体。
        MediaOpenError = 4,

        // Decoder 初始化失败。
        DecoderInitError = 5,

        // Pipeline 无法启动。
        PlaybackStartError = 6,

        // 播放过程中发生错误。
        PlaybackError = 7
    };

    void print_usage(const char* executable)
    {
        std::cout
            << "MiniAV - local audio/video player\n"
            << '\n'
            << "Usage:\n"
            << "  " << executable << " <media-file>\n"
            << "  " << executable << " --help\n"
            << "  " << executable << " --version\n"
            << '\n'
            << "Options:\n"
            << "  -h, --help     Show this help message\n"
            << "  --version      Show MiniAV version\n";
    }

    void print_version()
    {
        std::cout
            << "MiniAV "
            << MINIAV_VERSION
            << '\n';
    }

    int exit_code(ExitCode code)
    {
        return static_cast<int>(code);
    }

} // namespace

int main(int argc, char* argv[])
{
    if(argc != 2)
    {
        std::cerr << "Error: exactly one media file is required.\n\n";

        print_usage(argv[0]);

        return exit_code(ExitCode::UsageError);
    }

    const std::string argument = argv[1];

    if(argument == "--help" || argument == "-h")
    {
        print_usage(argv[0]);
        return exit_code(ExitCode::Success);
    }

    if(argument == "--version")
    {
        print_version();
        return exit_code(ExitCode::Success);
    }

    if(!argument.empty() && argument.front() == '-')
    {
        std::cerr
            << "Error: unknown option: "
            << argument
            << "\n\n";

        print_usage(argv[0]);

        return exit_code(ExitCode::UsageError);
    }

    const std::filesystem::path media_path(argument);

    std::error_code path_error;

    const bool exists = std::filesystem::exists(media_path, path_error);

    if(path_error)
    {
        std::cerr
            << "Error: unable to inspect media path: "
            << media_path
            << '\n';

        return exit_code(ExitCode::InputError);
    }

    if(!exists)
    {
        std::cerr
            << "Error: media file does not exist: "
            << media_path
            << '\n';

        return exit_code(ExitCode::InputError);
    }

    MediaPipeline pipeline;

    if(!pipeline.open(media_path.string()))
    {
        std::cerr
            << "Error: failed to open media file: "
            << media_path
            << '\n';

        return exit_code(ExitCode::MediaOpenError);
    }

    LOG_INFO("Opened media file successfully");

    if(!pipeline.prepare_decoder())
    {
        std::cerr << "Error: failed to initialize media decoders.\n";

        return exit_code(ExitCode::DecoderInitError);
    }

    if(!pipeline.start())
    {
        std::cerr << "Error: failed to start playback.\n";

        return exit_code(ExitCode::PlaybackStartError);
    }

    if(!pipeline.wait())
    {
        const std::string error = pipeline.error_message();

        std::cerr << "Error: playback failed";

        if(!error.empty())
        {
            std::cerr << ": " << error;
        }

        std::cerr << '\n';

        return exit_code(ExitCode::PlaybackError);
    }

    return exit_code(ExitCode::Success);
}