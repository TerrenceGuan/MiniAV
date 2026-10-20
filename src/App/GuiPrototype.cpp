#include "imgui.h"
#include "imgui_impl_sdl2.h"
#include "imgui_impl_sdlrenderer2.h"

#include "Player/AsyncPlayerController.h"
#include "Audio/SdlAudioOutput.h"
#include "Common/WindowsUtf8.h"
#include "Pipeline/MediaPipeline.h"
#include "Video/GuiVideoOutput.h"

#include <libavutil/pixfmt.h>
#include <atomic>
#include <array>
#include <cmath>

#include <SDL2/SDL.h>
#ifdef _WIN32
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#endif

#include <SDL2/SDL_syswm.h>
#include <cstring>
#include <string>
#include <iostream>
#include <chrono>
#include <thread>
#include <cstdint>
#include <mutex>
#include <algorithm>
#include <exception>
#include <limits>
#include <memory>
#include <vector>



#ifdef _WIN32

static bool select_media_file(
    HWND owner,
    std::string& selected_path)
{
    std::array<wchar_t, 32768> path{};

    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrFile = path.data();
    dialog.nMaxFile = static_cast<DWORD>(path.size());

    dialog.lpstrFilter =
        L"Media Files\0"
        L"*.mp4;*.mkv;*.mov;*.avi;*.flv;*.webm;"
        L"*.mp3;*.aac;*.m4a;*.wav;*.flac\0"
        L"All Files\0"
        L"*.*\0";

    dialog.nFilterIndex = 1;

    dialog.Flags =
        OFN_FILEMUSTEXIST |
        OFN_PATHMUSTEXIST |
        OFN_NOCHANGEDIR |
        OFN_EXPLORER;

    if(!GetOpenFileNameW(&dialog))
    {
        return false;
    }

    const auto utf8_path = miniav::wide_to_utf8(path.data());

    if(!utf8_path.has_value())
    {
        return false;
    }

    selected_path = *utf8_path;
    return true;
}

#endif

namespace
{

struct GuiDiagnosticsConfig
{
    bool enabled = false;
    std::string media_path;
    int cycles = 0;
    std::chrono::milliseconds play_duration{0};
    std::chrono::milliseconds idle_duration{0};
    std::chrono::milliseconds settle_duration{0};
};

bool parse_nonnegative_int(
    const char* text,
    int& value)
{
    try
    {
        const std::string input(text);
        std::size_t consumed = 0;
        const long parsed = std::stol(input, &consumed);

        if(consumed != input.size() ||
           parsed < 0 ||
           parsed > std::numeric_limits<int>::max())
        {
            return false;
        }

        value = static_cast<int>(parsed);
        return true;
    }
    catch(const std::exception&)
    {
        return false;
    }
}

bool parse_diagnostics_arguments(
    int argc,
    char* argv[],
    GuiDiagnosticsConfig& config,
    std::string& error)
{
    int play_milliseconds = 0;
    int idle_milliseconds = 0;
    int settle_milliseconds = 0;

    for(int index = 1; index < argc; ++index)
    {
        const std::string argument(argv[index]);

        auto require_value = [&]() -> const char*
        {
            if(index + 1 >= argc)
            {
                return nullptr;
            }

            ++index;
            return argv[index];
        };

        if(argument == "--diagnostic-media")
        {
            const char* value = require_value();

            if(!value)
            {
                error = "--diagnostic-media requires a path";
                return false;
            }

            config.media_path = value;
            config.enabled = true;
        }
        else if(argument == "--diagnostic-cycles")
        {
            const char* value = require_value();

            if(!value || !parse_nonnegative_int(value, config.cycles))
            {
                error = "--diagnostic-cycles requires a non-negative integer";
                return false;
            }

            config.enabled = true;
        }
        else if(argument == "--diagnostic-play-ms")
        {
            const char* value = require_value();

            if(!value || !parse_nonnegative_int(value, play_milliseconds))
            {
                error = "--diagnostic-play-ms requires a non-negative integer";
                return false;
            }

            config.enabled = true;
        }
        else if(argument == "--diagnostic-idle-ms")
        {
            const char* value = require_value();

            if(!value || !parse_nonnegative_int(value, idle_milliseconds))
            {
                error = "--diagnostic-idle-ms requires a non-negative integer";
                return false;
            }

            config.enabled = true;
        }
        else if(argument == "--diagnostic-settle-ms")
        {
            const char* value = require_value();

            if(!value || !parse_nonnegative_int(value, settle_milliseconds))
            {
                error = "--diagnostic-settle-ms requires a non-negative integer";
                return false;
            }

            config.enabled = true;
        }
        else
        {
            error = "unknown argument: " + argument;
            return false;
        }
    }

    config.play_duration =
        std::chrono::milliseconds(play_milliseconds);
    config.idle_duration =
        std::chrono::milliseconds(idle_milliseconds);
    config.settle_duration =
        std::chrono::milliseconds(settle_milliseconds);

    if(!config.enabled)
    {
        return true;
    }

    if(config.cycles > 0 &&
       (config.media_path.empty() || play_milliseconds <= 0))
    {
        error = "diagnostic cycles require --diagnostic-media and a positive --diagnostic-play-ms";
        return false;
    }

    if(config.cycles == 0 && idle_milliseconds <= 0)
    {
        error = "zero diagnostic cycles require a positive --diagnostic-idle-ms";
        return false;
    }

    return true;
}

enum class GuiDiagnosticPhase
{
    Disabled,
    Idle,
    SubmitOpen,
    WaitPlaying,
    Playing,
    WaitStopped,
    FinalSettle
};

} // namespace


int main(int argc, char* argv[])
{
#ifdef _WIN32
    std::vector<std::string> utf8_arguments;
    std::vector<char*> utf8_argv;
    int wide_argc = 0;
    LPWSTR* wide_argv = CommandLineToArgvW(GetCommandLineW(), &wide_argc);

    if(wide_argv == nullptr)
    {
        std::cerr << "Failed to read the Unicode command line\n";
        return 2;
    }

    utf8_arguments.reserve(static_cast<std::size_t>(wide_argc));

    for(int index = 0; index < wide_argc; ++index)
    {
        const auto argument = miniav::wide_to_utf8(wide_argv[index]);

        if(!argument.has_value())
        {
            LocalFree(wide_argv);
            std::cerr << "Failed to convert a command line argument to UTF-8\n";
            return 2;
        }

        utf8_arguments.push_back(*argument);
    }

    LocalFree(wide_argv);
    utf8_argv.reserve(utf8_arguments.size());

    for(std::string& argument : utf8_arguments)
    {
        utf8_argv.push_back(argument.data());
    }

    argc = static_cast<int>(utf8_argv.size());
    argv = utf8_argv.data();
#endif

    GuiDiagnosticsConfig diagnostics;
    std::string diagnostics_error;

    if(!parse_diagnostics_arguments(
           argc,
           argv,
           diagnostics,
           diagnostics_error))
    {
        std::cerr
            << "GUI diagnostics argument error: "
            << diagnostics_error
            << '\n';
        return 2;
    }

    SDL_SetMainReady();

    if(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0)
    {
        std::cerr
            << "SDL_Init failed: "
            << SDL_GetError()
            << '\n';

        return 1;
    }

#ifdef SDL_HINT_IME_SHOW_UI
    SDL_SetHint(SDL_HINT_IME_SHOW_UI, "1");
#endif

    SDL_Window* window = SDL_CreateWindow(
        "MiniAV",
        SDL_WINDOWPOS_CENTERED,
        SDL_WINDOWPOS_CENTERED,
        1366,
        768,
        SDL_WINDOW_SHOWN |
            SDL_WINDOW_RESIZABLE |
            SDL_WINDOW_ALLOW_HIGHDPI
    );

    if(window == nullptr)
    {
        std::cerr
            << "SDL_CreateWindow failed: "
            << SDL_GetError()
            << '\n';

        SDL_Quit();

        return 1;
    }

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");

    SDL_Renderer* renderer = SDL_CreateRenderer(
        window,
        -1,
        SDL_RENDERER_ACCELERATED |
            SDL_RENDERER_PRESENTVSYNC
    );

    if(renderer == nullptr)
    {
        std::cerr
            << "SDL_CreateRenderer failed: "
            << SDL_GetError()
            << '\n';

        SDL_DestroyWindow(window);
        SDL_Quit();

        return 1;
    }

    IMGUI_CHECKVERSION();

    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;

    ImGui::StyleColorsDark();

    if(!ImGui_ImplSDL2_InitForSDLRenderer(window, renderer))
    {
        std::cerr << "ImGui SDL2 backend initialization failed\n";

        ImGui::DestroyContext();
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        SDL_Quit();

        return 1;
    }

    if(!ImGui_ImplSDLRenderer2_Init(renderer))
    {
        std::cerr << "ImGui SDL renderer backend initialization failed\n";

        ImGui_ImplSDL2_Shutdown();
        ImGui::DestroyContext();

        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        SDL_Quit();

        return 1;
    }

    // 每次 Open 使用独立的 Mailbox。
    // GUI 与后台线程通过 shared_ptr 安全交换会话对象。
    std::shared_ptr<VideoFrameMailbox> active_mailbox;

    auto pipeline_factory = [&active_mailbox]() -> std::unique_ptr<MediaPipeline>
    {
        auto mailbox = std::make_shared<VideoFrameMailbox>();

        auto pipeline = std::make_unique<MediaPipeline>(
            std::make_unique<SdlAudioOutput>(),
            std::make_unique<GuiVideoOutput>(mailbox)
        );

        std::atomic_store(&active_mailbox, mailbox);

        return pipeline;
    };

    auto controller = std::make_unique<AsyncPlayerController>(pipeline_factory);

    bool running = true;

    char media_path[1024] = {};

    if(diagnostics.enabled &&
       diagnostics.media_path.size() >= sizeof(media_path))
    {
        std::cerr << "Diagnostic media path is too long\n";
        controller->request_close();
        controller.reset();
        ImGui_ImplSDLRenderer2_Shutdown();
        ImGui_ImplSDL2_Shutdown();
        ImGui::DestroyContext();
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 2;
    }

    if(diagnostics.enabled && !diagnostics.media_path.empty())
    {
        std::memcpy(
            media_path,
            diagnostics.media_path.c_str(),
            diagnostics.media_path.size() + 1);
    }

    float seek_preview = 0.0F;
    bool seek_dragging = false;

    auto request_close = [&]()
    {
        if(!running)
        {
            return;
        }

        running = false;

        controller->request_close();
    };

    SDL_Texture* video_texture = nullptr;

    int texture_width = 0;
    int texture_height = 0;

    std::shared_ptr<VideoFrameMailbox> displayed_mailbox;

    std::uint64_t minimum_generation = 0;

    bool waiting_for_new_session = false;
    bool video_frame_ready = false;

    GuiDiagnosticPhase diagnostic_phase =
        diagnostics.enabled
            ? (diagnostics.idle_duration.count() > 0
                ? GuiDiagnosticPhase::Idle
                : GuiDiagnosticPhase::SubmitOpen)
            : GuiDiagnosticPhase::Disabled;

    int diagnostic_completed_cycles = 0;
    int diagnostic_exit_code = 0;
    std::size_t diagnostic_volume_updates = 0;
    bool diagnostic_idle_completed = diagnostics.idle_duration.count() == 0;
    bool diagnostic_settle_completed =
        diagnostics.cycles == 0 ||
        diagnostics.settle_duration.count() == 0;

    const auto diagnostic_started_at = std::chrono::steady_clock::now();
    auto diagnostic_play_started_at = diagnostic_started_at;
    auto diagnostic_last_volume_update = diagnostic_started_at;
    auto diagnostic_deadline = diagnostic_started_at;

    auto clear_video_texture = [&]()
    {
        if(video_texture)
        {
            SDL_DestroyTexture(video_texture);
            video_texture = nullptr;
        }

        texture_width = 0;
        texture_height = 0;
        video_frame_ready = false;
    };

    while(running)
    {
        SDL_Event event;

        while(SDL_PollEvent(&event))
        {
            ImGui_ImplSDL2_ProcessEvent(&event);

            if(event.type == SDL_QUIT)
            {
                request_close();
            }

            if(
                event.type == SDL_WINDOWEVENT &&
                event.window.event == SDL_WINDOWEVENT_CLOSE &&
                event.window.windowID == SDL_GetWindowID(window))
            {
                request_close();
            }
        }

        // 获取当前播放会话的视频 Mailbox。
        const auto mailbox =
            std::atomic_load(&active_mailbox);

        // 新播放会话开始时，丢弃上一会话的显示资源。
        if(mailbox != displayed_mailbox)
        {
            displayed_mailbox = mailbox;
            minimum_generation = 0;
            clear_video_texture();

            if(mailbox)
            {
                waiting_for_new_session = false;
            }
        }

        // GUI 主线程非阻塞获取最新视频帧。
        if(!waiting_for_new_session && mailbox)
        {
            auto pending = mailbox->try_take();

            if(pending &&
            pending->data &&
            pending->generation >= minimum_generation &&
            pending->generation == mailbox->generation())
            {
                const AVFrame& frame = *pending->data;

                if(frame.format == AV_PIX_FMT_YUV420P &&
                frame.width > 0 &&
                frame.height > 0)
                {
                    // 原始视频尺寸改变时，重新创建 SDL Texture。
                    if(!video_texture ||
                    frame.width != texture_width ||
                    frame.height != texture_height)
                    {
                        clear_video_texture();

                        video_texture = SDL_CreateTexture(
                            renderer,
                            SDL_PIXELFORMAT_IYUV,
                            SDL_TEXTUREACCESS_STREAMING,
                            frame.width,
                            frame.height
                        );

                        if(video_texture)
                        {
                            texture_width = frame.width;
                            texture_height = frame.height;
                        }
                        else
                        {
                            std::cerr
                                << "SDL_CreateTexture failed: "
                                << SDL_GetError() << '\n';
                        }
                    }

                    // 上传前再次检查 generation。
                    if(video_texture &&
                    pending->generation == mailbox->generation() &&
                    pending->generation >= minimum_generation)
                    {
                        if(SDL_UpdateYUVTexture(
                            video_texture,
                            nullptr,
                            frame.data[0],
                            frame.linesize[0],
                            frame.data[1],
                            frame.linesize[1],
                            frame.data[2],
                            frame.linesize[2]) == 0)
                        {
                            video_frame_ready = true;
                        }
                        else
                        {
                            std::cerr
                                << "SDL_UpdateYUVTexture failed: "
                                << SDL_GetError() << '\n';
                        }
                    }
                }
            }
        }

        ImGui_ImplSDLRenderer2_NewFrame();
        ImGui_ImplSDL2_NewFrame();

        ImGui::NewFrame();

        ImGui::SetNextWindowPos(
            ImVec2(20.0F, 20.0F),
            ImGuiCond_FirstUseEver
        );

        ImGui::SetNextWindowSize(
            ImVec2(500.0F, 300.0F),
            ImGuiCond_FirstUseEver
        );

        ImGui::Begin("MiniAV Controls");

        const AsyncPlayerStatus status = controller->status();
        const PlayerSnapshot& player = status.player;

        if(diagnostics.enabled)
        {
            const auto now = std::chrono::steady_clock::now();

            auto fail_diagnostics = [&](const std::string& message)
            {
                std::cerr
                    << "GUI_DIAGNOSTIC_ERROR "
                    << message
                    << '\n';
                diagnostic_exit_code = 1;
                request_close();
            };

            switch(diagnostic_phase)
            {
            case GuiDiagnosticPhase::Idle:
                if(now - diagnostic_started_at >= diagnostics.idle_duration)
                {
                    diagnostic_idle_completed = true;

                    std::cout
                        << "GUI_DIAGNOSTIC idleComplete milliseconds="
                        << diagnostics.idle_duration.count()
                        << '\n';

                    if(diagnostics.cycles == 0)
                    {
                        request_close();
                    }
                    else
                    {
                        diagnostic_phase = GuiDiagnosticPhase::SubmitOpen;
                    }
                }
                break;

            case GuiDiagnosticPhase::SubmitOpen:
            {
                PlayerCommand command;
                command.type = PlayerCommandType::Open;
                command.filename = diagnostics.media_path;

                if(!controller->submit(std::move(command)))
                {
                    fail_diagnostics("Open command was rejected");
                    break;
                }

                waiting_for_new_session = true;
                clear_video_texture();
                diagnostic_deadline = now + std::chrono::seconds(15);
                diagnostic_phase = GuiDiagnosticPhase::WaitPlaying;
                break;
            }

            case GuiDiagnosticPhase::WaitPlaying:
                if(player.state == PlayerState::Playing)
                {
                    diagnostic_play_started_at = now;
                    diagnostic_last_volume_update = now;

                    PlayerCommand volume_command;
                    volume_command.type = PlayerCommandType::SetVolume;
                    volume_command.volume = static_cast<double>(
                        diagnostic_volume_updates % 11) / 10.0;

                    if(!controller->submit(std::move(volume_command)))
                    {
                        fail_diagnostics(
                            "Initial runtime volume command was rejected");
                        break;
                    }

                    ++diagnostic_volume_updates;
                    diagnostic_phase = GuiDiagnosticPhase::Playing;
                }
                else if(player.state == PlayerState::Error)
                {
                    fail_diagnostics(
                        "Open failed: " + player.error_message);
                }
                else if(now >= diagnostic_deadline)
                {
                    fail_diagnostics("Timed out waiting for Playing");
                }
                break;

            case GuiDiagnosticPhase::Playing:
                if(player.state == PlayerState::Error)
                {
                    fail_diagnostics(
                        "Playback failed: " + player.error_message);
                }
                else if(player.state == PlayerState::Completed)
                {
                    fail_diagnostics(
                        "Media reached EOF before the requested diagnostic interval");
                }
                else if(now - diagnostic_play_started_at >=
                        diagnostics.play_duration)
                {
                    PlayerCommand command;
                    command.type = PlayerCommandType::Stop;

                    if(!controller->submit(std::move(command)))
                    {
                        fail_diagnostics("Stop command was rejected");
                        break;
                    }

                    waiting_for_new_session = true;
                    clear_video_texture();
                    diagnostic_deadline = now + std::chrono::seconds(15);
                    diagnostic_phase = GuiDiagnosticPhase::WaitStopped;
                }
                else if(now - diagnostic_last_volume_update >=
                        std::chrono::milliseconds(250))
                {
                    PlayerCommand volume_command;
                    volume_command.type = PlayerCommandType::SetVolume;
                    volume_command.volume = static_cast<double>(
                        diagnostic_volume_updates % 11) / 10.0;

                    if(!controller->submit(std::move(volume_command)))
                    {
                        fail_diagnostics(
                            "Runtime volume command was rejected");
                        break;
                    }

                    ++diagnostic_volume_updates;
                    diagnostic_last_volume_update = now;

                    if(diagnostic_volume_updates % 8 == 0)
                    {
                        PlayerCommand mute_command;
                        mute_command.type = PlayerCommandType::SetMuted;
                        mute_command.muted =
                            (diagnostic_volume_updates / 8) % 2 != 0;

                        if(!controller->submit(std::move(mute_command)))
                        {
                            fail_diagnostics(
                                "Runtime mute command was rejected");
                        }
                    }
                }
                break;

            case GuiDiagnosticPhase::WaitStopped:
                if(player.state == PlayerState::Stopped)
                {
                    ++diagnostic_completed_cycles;

                    std::cout
                        << "GUI_DIAGNOSTIC cycle="
                        << diagnostic_completed_cycles
                        << "/"
                        << diagnostics.cycles
                        << '\n';

                    if(diagnostic_completed_cycles >= diagnostics.cycles)
                    {
                        if(diagnostics.settle_duration.count() > 0)
                        {
                            diagnostic_deadline =
                                now + diagnostics.settle_duration;
                            diagnostic_phase =
                                GuiDiagnosticPhase::FinalSettle;
                        }
                        else
                        {
                            request_close();
                        }
                    }
                    else
                    {
                        diagnostic_phase = GuiDiagnosticPhase::SubmitOpen;
                    }
                }
                else if(player.state == PlayerState::Error)
                {
                    fail_diagnostics(
                        "Stop failed: " + player.error_message);
                }
                else if(now >= diagnostic_deadline)
                {
                    fail_diagnostics("Timed out waiting for Stopped");
                }
                break;

            case GuiDiagnosticPhase::FinalSettle:
                if(now >= diagnostic_deadline)
                {
                    diagnostic_settle_completed = true;
                    std::cout
                        << "GUI_DIAGNOSTIC settleComplete milliseconds="
                        << diagnostics.settle_duration.count()
                        << '\n';
                    request_close();
                }
                break;

            case GuiDiagnosticPhase::Disabled:
                break;
            }
        }

        ImGui::InputText(
            "Media Path",
            media_path,
            sizeof(media_path)
        );


        #ifdef _WIN32

        ImGui::SameLine();

        if(ImGui::Button("Browse"))
        {
            std::string selected_path;

            SDL_SysWMinfo wm_info{};
            SDL_VERSION(&wm_info.version);

            if(SDL_GetWindowWMInfo(window, &wm_info))
            {
                HWND hwnd = wm_info.info.win.window;

                if(select_media_file(hwnd, selected_path))
                {
                    if(selected_path.size() < sizeof(media_path))
                    {
                        std::memcpy(
                            media_path,
                            selected_path.c_str(),
                            selected_path.size() + 1
                        );
                    }
                }
            }
        }

        #endif


        if(ImGui::Button("Open File"))
        {
            PlayerCommand command;
            command.type = PlayerCommandType::Open;
            command.filename = media_path;

            if(controller->submit(std::move(command)))
            {
                waiting_for_new_session = true;
                clear_video_texture();
            }
        }

        ImGui::SameLine();

        const bool is_playing = player.state == PlayerState::Playing;

        const bool is_paused = player.state == PlayerState::Paused;

        ImGui::BeginDisabled(!is_playing && !is_paused);

        if(ImGui::Button(is_paused ? "Resume" : "Pause"))
        {
            PlayerCommand command;
            command.type = is_paused
                ? PlayerCommandType::Resume
                : PlayerCommandType::Pause;

            controller->submit(std::move(command));
        }

        ImGui::EndDisabled();

        ImGui::SameLine();

        if(ImGui::Button("Stop"))
        {
            PlayerCommand command;
            command.type = PlayerCommandType::Stop;

            if(controller->submit(std::move(command)))
            {
                clear_video_texture();
            }

            waiting_for_new_session = true;
            clear_video_texture();
        }

        ImGui::Separator();

        const char* state_text = "Unknown";

        switch(player.state)
        {
        case PlayerState::Idle:
            state_text = "Idle";
            break;
        case PlayerState::Playing:
            state_text = "Playing";
            break;
        case PlayerState::Paused:
            state_text = "Paused";
            break;
        case PlayerState::Seeking:
            state_text = "Seeking";
            break;
        case PlayerState::Stopping:
            state_text = "Stopping";
            break;
        case PlayerState::Completed:
            state_text = "Completed";
            break;
        case PlayerState::Error:
            state_text = "Error";
            break;
        default:
            break;
        }

        ImGui::Text("State: %s", state_text);

        ImGui::Text(
            "Position: %.2f s",
            player.position_seconds
        );

        const bool duration_known = player.duration_seconds.has_value();
        const double duration_seconds = player.duration_seconds.value_or(0.0);

        if(duration_known)
        {
            ImGui::Text("Duration: %.2f s", duration_seconds);
        }
        else
        {
            ImGui::TextUnformatted("Duration: Unknown");
        }


        ImGui::Separator();

        if(ImGui::CollapsingHeader("Media Information",ImGuiTreeNodeFlags_DefaultOpen))
        {
            if(!player.media_info.has_video && !player.media_info.has_audio)
            {
                ImGui::TextDisabled("No media information available");
            }
            else
            {
                const MediaInfo& info = player.media_info;

                if(info.has_video)
                {
                    ImGui::TextUnformatted("Video");

                    ImGui::BulletText(
                        "Codec: %s",
                        info.video_codec.c_str()
                    );

                    ImGui::BulletText(
                        "Resolution: %d x %d",
                        info.video_width,
                        info.video_height
                    );
                }
                else
                {
                    ImGui::TextDisabled("Video: None");
                }

                ImGui::Spacing();

                if(info.has_audio)
                {
                    ImGui::TextUnformatted("Audio");

                    ImGui::BulletText(
                        "Codec: %s",
                        info.audio_codec.c_str()
                    );

                    ImGui::BulletText(
                        "Sample Rate: %d Hz",
                        info.audio_sample_rate
                    );

                    ImGui::BulletText(
                        "Channels: %d",
                        info.audio_channels
                    );
                }
                else
                {
                    ImGui::TextDisabled("Audio: None");
                }
            }
        }


        const bool can_seek =
            (is_playing || is_paused) &&
            duration_known &&
            duration_seconds > 0.0;

        ImGui::BeginDisabled(!can_seek);

        if(!seek_dragging)
        {
            seek_preview = static_cast<float>(
                std::clamp(
                    player.position_seconds,
                    0.0,
                    duration_known
                        ? duration_seconds
                        : 0.0
                )
            );
        }

        const float seek_max = static_cast<float>(
            std::max(1.0, duration_seconds)
        );

        ImGui::SliderFloat(
            "Progress",
            &seek_preview,
            0.0F,
            seek_max,
            "%.1f s"
        );

        if(ImGui::IsItemActivated())
        {
            seek_dragging = true;
        }

        if(ImGui::IsItemDeactivated())
        {
            if(seek_dragging && can_seek)
            {
                PlayerCommand command;
                command.type = PlayerCommandType::Seek;
                command.seconds = static_cast<double>(seek_preview);

                const bool accepted = controller->submit(std::move(command));

                if(accepted)
                {
                    if(displayed_mailbox)
                    {
                        minimum_generation =
                            std::max(
                                minimum_generation,
                                displayed_mailbox->generation() + 1);
                    }

                    std::cout
                        << "[GUI] Seek accepted, minimum_generation="
                        << minimum_generation
                        << '\n';

                    clear_video_texture();
                }

                std::cout
                    << "[GUI] Seek submitted: "
                    << seek_preview
                    << " seconds, accepted="
                    << accepted
                    << '\n';
            }

            seek_dragging = false;
        }

        ImGui::EndDisabled();

        if(!player.error_message.empty())
        {
            ImGui::TextWrapped(
                "Player Error: %s",
                player.error_message.c_str()
            );
        }

        if(status.command.phase == CommandPhase::Failed)
        {
            ImGui::TextWrapped(
                "Command Error: %s",
                status.command.error_message.c_str()
            );
        }

        ImGui::Text(
            "Pending commands: %zu",
            status.pending_commands
        );

        ImGui::Separator();

        float volume_percent = static_cast<float>(player.volume * 100.0);

        if(ImGui::SliderFloat(
            "Volume",
            &volume_percent,
            0.0F,
            100.0F,
            "%.0f%%"))
        {
            PlayerCommand command;
            command.type = PlayerCommandType::SetVolume;
            command.volume = static_cast<double>(volume_percent) / 100.0;

            controller->submit(std::move(command));
        }

        bool muted = player.muted;

        if(ImGui::Checkbox("Mute", &muted))
        {
            PlayerCommand command;
            command.type = PlayerCommandType::SetMuted;
            command.muted = muted;

            controller->submit(std::move(command));
        }


        ImGui::TextUnformatted("Video output: GUI SDL Renderer");

        if(ImGui::Button("Close"))
        {
            request_close();
        }

        ImGui::End();
        ImGui::Render();

        SDL_RenderClear(renderer);

        int output_width = 0;
        int output_height = 0;

        SDL_GetRendererOutputSize(
            renderer,
            &output_width,
            &output_height
        );

        // 为左边控制面板预留空间。
        const int panel_width = 540;
        const int margin = 20;

        SDL_Rect video_area{
            panel_width,
            margin,
            std::max(1, output_width - panel_width - margin),
            std::max(1, output_height - margin * 2)
        };

        SDL_SetRenderDrawColor(
            renderer, 0, 0, 0, 255);

        SDL_RenderFillRect(renderer, &video_area);

        if(video_texture &&
        video_frame_ready &&
        texture_width > 0 &&
        texture_height > 0)
        {
            const double scale = std::min(
                static_cast<double>(video_area.w) / texture_width,
                static_cast<double>(video_area.h) / texture_height
            );

            const int target_width = std::max(
                1,
                static_cast<int>(std::lround(
                    texture_width * scale)));

            const int target_height = std::max(
                1,
                static_cast<int>(std::lround(
                    texture_height * scale)));

            SDL_Rect destination{
                video_area.x +
                    (video_area.w - target_width) / 2,
                video_area.y +
                    (video_area.h - target_height) / 2,
                target_width,
                target_height
            };

            SDL_RenderCopy(
                renderer,
                video_texture,
                nullptr,
                &destination
            );
        }

        ImGui_ImplSDLRenderer2_RenderDrawData(
            ImGui::GetDrawData(),
            renderer
        );

        SDL_RenderPresent(renderer);
    }

    // 等待真实 Controller 完成退出和资源回收。
    controller.reset();

    // SDL Texture 由 GUI 主线程销毁。
    clear_video_texture();

    ImGui_ImplSDLRenderer2_Shutdown();
    ImGui_ImplSDL2_Shutdown();

    ImGui::DestroyContext();

    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);

    SDL_Quit();

    if(diagnostics.enabled)
    {
        if(diagnostic_exit_code == 0 &&
           (!diagnostic_idle_completed ||
            !diagnostic_settle_completed ||
            diagnostic_completed_cycles != diagnostics.cycles))
        {
            diagnostic_exit_code = 1;
        }

        std::cout
            << "GUI_DIAGNOSTIC_SUMMARY completedCycles="
            << diagnostic_completed_cycles
            << " requestedCycles="
            << diagnostics.cycles
            << " volumeUpdates="
            << diagnostic_volume_updates
            << " settleCompleted="
            << (diagnostic_settle_completed ? "true" : "false")
            << " elapsedSeconds="
            << std::chrono::duration<double>(
                   std::chrono::steady_clock::now() -
                   diagnostic_started_at).count()
            << " exitCode="
            << diagnostic_exit_code
            << '\n';
    }

    return diagnostic_exit_code;
}
