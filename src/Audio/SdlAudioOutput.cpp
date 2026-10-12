#include "Audio/SdlAudioOutput.h"
#include "Common/Logger.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace
{
std::string sdl_version_string(const SDL_version& version)
{
    return std::to_string(version.major) + "." +
           std::to_string(version.minor) + "." +
           std::to_string(version.patch);
}
}

SdlAudioOutput::~SdlAudioOutput()
{
    close(AudioCloseMode::Discard);
}

bool SdlAudioOutput::open(int sample_rate, int channels)
{
    if(sample_rate <= 0 || channels <= 0)
    {
        LOG_ERROR("Invalid SDL audio output format");
        return false;
    }

    if(device_id_ != 0)  //检验是否重复打开同一设备
    {
        return sample_rate == sample_rate_ && channels == channels_;
    }

    stop_requested_.store(false, std::memory_order_relaxed);

    if(SDL_InitSubSystem(SDL_INIT_AUDIO) != 0)
    {
        LOG_ERROR(std::string("SDL audio subsystem init failed: ") + SDL_GetError());

        return false;
    }

    audio_subsystem_initialized_ = true;

    SDL_version compiledVersion{};
    SDL_version linkedVersion{};
    SDL_VERSION(&compiledVersion);
    SDL_GetVersion(&linkedVersion);
    const char* audioDriver = SDL_GetCurrentAudioDriver();
    const int playbackDeviceCount = SDL_GetNumAudioDevices(0);

    LOG_INFO(
        "SDL audio runtime: compiled=" + sdl_version_string(compiledVersion) +
        ", linked=" + sdl_version_string(linkedVersion) +
        ", driver=" + (audioDriver ? std::string(audioDriver) : std::string("unknown")) +
        ", playbackDevices=" + std::to_string(playbackDeviceCount)
    );

    if(playbackDeviceCount > 0)
    {
        const char* firstDevice = SDL_GetAudioDeviceName(0, 0);

        if(firstDevice)
        {
            LOG_INFO(std::string("SDL first playback device: ") + firstDevice);
        }
    }

    SDL_AudioSpec desired{};
    SDL_AudioSpec obtained{};

    desired.freq = sample_rate;
    desired.format = AUDIO_S16SYS;
    desired.channels = static_cast<Uint8>(channels);

    // SDL 内部一次处理的 sample frames 数量。
    // 使用常见的小缓冲值，兼顾输出延迟和调度余量。
    desired.samples = 1024;

    // callback == nullptr 表示使用 SDL_QueueAudio push 模式。
    desired.callback = nullptr;
    desired.userdata = nullptr;

    device_id_ = SDL_OpenAudioDevice(nullptr,0,&desired,&obtained,0);

    if(device_id_ == 0)
    {
        LOG_ERROR(std::string("SDL_OpenAudioDevice failed: ") +SDL_GetError());

        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        audio_subsystem_initialized_ = false;

        return false;
    }

    if(obtained.freq != sample_rate ||obtained.format != AUDIO_S16SYS ||
        obtained.channels != static_cast<Uint8>(channels))
    {
        LOG_ERROR("SDL returned unexpected audio format");

        SDL_CloseAudioDevice(device_id_);
        device_id_ = 0;

        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        audio_subsystem_initialized_ = false;

        return false;
    }

    sample_rate_ = sample_rate;
    channels_ = channels;
    device_samples_ = obtained.samples;
    total_submitted_samples_ = 0;
    frozen_clock_seconds_ = 0.0;

    const std::uint64_t bytesPerSecond =
        static_cast<std::uint64_t>(sample_rate_) *
        static_cast<std::uint64_t>(channels_) *
        sizeof(std::int16_t);

    max_queued_bytes_ = static_cast<Uint32>(bytesPerSecond * kMaxQueuedDurationMs / 1000);

    LOG_INFO(
        "SdlAudioOutput opened: sample_rate=" +
        std::to_string(sample_rate_) +
        ", channels=" +
        std::to_string(channels_) +
        ", format=" +
        std::to_string(obtained.format) +
        ", deviceSamples=" +
        std::to_string(device_samples_) +
        ", maxQueuedBytes=" +
        std::to_string(max_queued_bytes_)
    );

    // SDL2 音频设备打开后默认暂停。
    // 这里正式启动播放。
    SDL_PauseAudioDevice(device_id_, 0);

    LOG_INFO(
        "SDL audio device status after unpause=" +
        std::to_string(
            static_cast<int>(
                SDL_GetAudioDeviceStatus(device_id_)
            )
        )
    );

    return true;
}

bool SdlAudioOutput::write(const AudioBuffer& buffer)
{
    if(device_id_ == 0)
    {
        LOG_ERROR("SdlAudioOutput is not opened");
        return false;
    }

    if(!validate_buffer(buffer))
    {
        return false;
    }

    if(buffer.data.empty())
    {
        return true;
    }

    if(buffer.data.size() > static_cast<std::size_t>(std::numeric_limits<Uint32>::max()))
    {
        LOG_ERROR("AudioBuffer is too large for SDL_QueueAudio");
        return false;
    }

    while(true)
    {
        Uint32 queuedBytes = 0;

        {
            std::lock_guard<std::mutex> lock(mutex_);

            if(device_id_ == 0)
            {
                LOG_ERROR("SdlAudioOutput is not opened (after lock)");
                return false;
            }
            queuedBytes = SDL_GetQueuedAudioSize(device_id_);
        }

        if(queuedBytes < max_queued_bytes_)
        {
            break;
        }

        if(stop_requested_.load(std::memory_order_relaxed))
        {
            return false;
        }

        SDL_Delay(5);
    }

    if(stop_requested_.load(std::memory_order_relaxed))
    {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    if(device_id_ == 0)
    {
        LOG_ERROR("SdlAudioOutput is not opened (after lock)");
        return false;
    }

    
    const double current_volume = volume_.load(std::memory_order_relaxed);

    const bool current_muted = muted_.load(std::memory_order_relaxed);

    const double gain = current_muted ? 0.0 : current_volume;

    const void* output_data = buffer.data.data();

    // 只在需要改变音量时复制 PCM。
    // 原始音量 100% 时直接使用原始缓冲区。
    std::vector<std::uint8_t> adjusted_pcm;

    if(gain != 1.0)
    {
        adjusted_pcm.resize(buffer.data.size());

        constexpr std::size_t kSampleBytes = sizeof(std::int16_t);

        for(std::size_t offset = 0; offset < buffer.data.size(); offset += kSampleBytes)
        {
            std::int16_t sample = 0;

            std::memcpy(&sample, buffer.data.data() + offset, kSampleBytes);

            const long scaled = std::lround(static_cast<double>(sample) * gain);

            const auto output_sample =
                static_cast<std::int16_t>(std::clamp(scaled, -32768L, 32767L));

            std::memcpy(adjusted_pcm.data() + offset, &output_sample, kSampleBytes);
        }

        output_data = adjusted_pcm.data();
    }

    const int result = SDL_QueueAudio(
        device_id_,
        output_data,
        static_cast<Uint32>(buffer.data.size())
    );


    if(result < 0)
    {
        LOG_ERROR(std::string("SDL_QueueAudio failed: ") + SDL_GetError() );

        return false;
    }

    total_submitted_samples_ += static_cast<std::uint64_t>(buffer.samples);

    static std::uint64_t writeCount = 0;
    ++writeCount;

    if(writeCount <= 5 || writeCount % 50 == 0)
    {
        const Uint32 queuedBytes =
            SDL_GetQueuedAudioSize(device_id_);

        const auto status =
            SDL_GetAudioDeviceStatus(device_id_);

        LOG_INFO(
            "Audio write: count=" +
            std::to_string(writeCount) +
            ", bufferSamples=" +
            std::to_string(buffer.samples) +
            ", totalSubmitted=" +
            std::to_string(total_submitted_samples_) +
            ", queuedBytes=" +
            std::to_string(queuedBytes) +
            ", deviceStatus=" +
            std::to_string(static_cast<int>(status))
        );
    }

    return true;
}

void SdlAudioOutput::close(AudioCloseMode mode)
{
    if(device_id_ != 0)
    {
        bool completedDrain = (mode == AudioCloseMode::Drain);

        if(completedDrain)  //正常关闭
        {
            while(true)
            {
                Uint32 queuedBytes = 0;

                {
                    std::lock_guard<std::mutex> lock(mutex_);

                    if(device_id_ == 0)
                    {
                        break;
                    }

                    queuedBytes = SDL_GetQueuedAudioSize(device_id_);
                }

                if(queuedBytes == 0)
                {
                    break;
                }

                if(stop_requested_.load(std::memory_order_relaxed))
                {
                    completedDrain = false;
                    break;
                }

                SDL_Delay(10);
            }
            /*
                SDL_GetQueuedAudioSize() == 0 只能说明：
                PCM 已经从 SDL queue 送到硬件。
                它不能精确证明声卡已经播放到了最后一个 sample。
                这里额外等待一个 SDL device period，
                降低最后一小段声音被 close 截断的概率。
                真正精确的播放进度留到 Audio Clock 阶段处理。
            */
            if(completedDrain && sample_rate_ > 0 && device_samples_ > 0)
            {
                const Uint32 devicePeriodMs =
                    static_cast<Uint32>(
                        (
                            static_cast<std::uint64_t>(device_samples_) * 1000  +
                            static_cast<std::uint64_t>(sample_rate_) - 1
                        )
                            / static_cast<std::uint64_t>(sample_rate_)
                    );

                Uint32 waitedMs = 0;

                while(waitedMs < devicePeriodMs)
                {
                    if(stop_requested_.load(std::memory_order_relaxed))
                    {
                        completedDrain = false;
                        break;
                    }

                    SDL_Delay(1);
                    ++waitedMs;
                }
            }
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);

            frozen_clock_seconds_ = calculate_clock_seconds_locked();

            if(!completedDrain)
            {
                SDL_ClearQueuedAudio(device_id_);
            }

            SDL_PauseAudioDevice(device_id_, 1);

            SDL_CloseAudioDevice(device_id_);

            device_id_ = 0;
        }

        LOG_INFO(completedDrain
                ? "SdlAudioOutput closed with drain"
                : "SdlAudioOutput closed without drain"
        );
    }

    if(audio_subsystem_initialized_)
    {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        audio_subsystem_initialized_ = false;
    }

    sample_rate_ = 0;
    channels_ = 0;
    max_queued_bytes_ = 0;
    device_samples_ = 0;
}

bool SdlAudioOutput::validate_buffer(const AudioBuffer& buffer) const
{
    if(buffer.sample_rate != sample_rate_ || buffer.channels != channels_ || buffer.samples < 0)
    {
        LOG_ERROR("Invalid AudioBuffer format for SDL output");
        return false;
    }

    const std::size_t expectedBytes =
        static_cast<std::size_t>(buffer.samples) *
        static_cast<std::size_t>(buffer.channels) *
        sizeof(std::int16_t);

    if(buffer.data.size() != expectedBytes)
    {
        LOG_ERROR("Invalid PCM buffer size for SDL output");
        return false;
    }

    return true;
}


void SdlAudioOutput::request_stop()
{
    stop_requested_.store(true, std::memory_order_relaxed);
}

double SdlAudioOutput::clock_seconds() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    return calculate_clock_seconds_locked();
}

double SdlAudioOutput::calculate_clock_seconds_locked() const
{
    if(device_id_ == 0 || sample_rate_ <= 0 || channels_ <= 0)
    {
        return frozen_clock_seconds_;
    }

    const std::uint64_t bytesPerSampleFrame = static_cast<std::uint64_t>(channels_) * sizeof(std::int16_t);

    if(bytesPerSampleFrame == 0)
    {
        return frozen_clock_seconds_;
    }

    const std::uint64_t queuedBytes = static_cast<std::uint64_t>(SDL_GetQueuedAudioSize(device_id_));

    const std::uint64_t queuedSampleFrames = queuedBytes / bytesPerSampleFrame;

    const std::uint64_t playedSamples =
        total_submitted_samples_ > queuedSampleFrames ? total_submitted_samples_ - queuedSampleFrames : 0;

    return static_cast<double>(playedSamples) / static_cast<double>(sample_rate_);
}


bool SdlAudioOutput::clock_started() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    return total_submitted_samples_ > 0;
}

void SdlAudioOutput::pause()
{
    std::lock_guard<std::mutex> lock(mutex_);

    if(device_id_ == 0)
    {
        return;
    }

    SDL_PauseAudioDevice(device_id_, 1);

    LOG_INFO("SDL audio device paused");
}

void SdlAudioOutput::resume()
{
    std::lock_guard<std::mutex> lock(mutex_);

    if(device_id_ == 0)
    {
        return;
    }

    SDL_PauseAudioDevice(device_id_, 0);

    LOG_INFO("SDL audio device resumed");
}

void SdlAudioOutput::reset_for_seek()
{
    std::lock_guard<std::mutex> lock(mutex_);

    if(device_id_ != 0)
    {
        SDL_ClearQueuedAudio(device_id_);
    }

    total_submitted_samples_ = 0;
    frozen_clock_seconds_ = 0.0;

    LOG_INFO("SDL audio output reset for seek");
}


bool SdlAudioOutput::set_volume(double volume)
{
    if(!std::isfinite(volume) || volume < 0.0 || volume > 1.0)
    {
        return false;
    }

    volume_.store(volume, std::memory_order_relaxed);
    return true;
}

void SdlAudioOutput::set_muted(bool muted)
{
    muted_.store(muted, std::memory_order_relaxed);
}

double SdlAudioOutput::volume() const
{
    return volume_.load(std::memory_order_relaxed);
}

bool SdlAudioOutput::muted() const
{
    return muted_.load(std::memory_order_relaxed);
}
