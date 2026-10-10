#include "Video/SdlVideoOutput.h"

#include "Common/Logger.h"

#include <algorithm>
#include <cmath>

SdlVideoOutput::SdlVideoOutput() = default;

SdlVideoOutput::~SdlVideoOutput()
{
    close();
}

bool SdlVideoOutput::open(int width, int height)
{
    if(opened_)
    {
        return true;
    }

    if(width <= 0 || height <= 0)
    {
        LOG_ERROR("SdlVideoOutput invalid video size");
        return false;
    }

    if(SDL_InitSubSystem(SDL_INIT_VIDEO) != 0)
    {
        LOG_ERROR("SDL video subsystem init failed: " + std::string(SDL_GetError()));

        return false;
    }

    constexpr int kMaxWindowWidth = 960;
    constexpr int kMaxWindowHeight = 540;

    const double scale = std::min({
        1.0,
        static_cast<double>(kMaxWindowWidth) / width,
        static_cast<double>(kMaxWindowHeight) / height
    });

    const int window_width =
        std::max(1, static_cast<int>(std::lround(width * scale)));

    const int window_height =
        std::max(1, static_cast<int>(std::lround(height * scale)));

    window_.reset(
        SDL_CreateWindow(
            "MiniAV",
            SDL_WINDOWPOS_CENTERED,
            SDL_WINDOWPOS_CENTERED,
            window_width,
            window_height,
            SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE
        )
    );

    if(!window_)
    {
        LOG_ERROR("SDL_CreateWindow failed: " +std::string(SDL_GetError()));

        SDL_QuitSubSystem(SDL_INIT_VIDEO);

        return false;
    }

    renderer_.reset( SDL_CreateRenderer(window_.get(), -1, SDL_RENDERER_ACCELERATED));

    if(!renderer_)
    {
        LOG_ERROR("SDL_CreateRenderer failed: " + std::string(SDL_GetError()));

        window_.reset();

        SDL_QuitSubSystem(SDL_INIT_VIDEO);

        return false;
    }

    texture_.reset(SDL_CreateTexture(renderer_.get(),SDL_PIXELFORMAT_IYUV,SDL_TEXTUREACCESS_STREAMING,width,height));

    if(!texture_)
    {
        LOG_ERROR("SDL_CreateTexture failed: " + std::string(SDL_GetError()));

        renderer_.reset();

        window_.reset();

        SDL_QuitSubSystem(SDL_INIT_VIDEO);

        return false;
    }

    width_ = width;
    height_ = height;
    opened_ = true;

    LOG_INFO("SdlVideoOutput opened: width=" + std::to_string(width_) + ", height=" + std::to_string(height_));

    return true;
}

bool SdlVideoOutput::render(const AVFrame& frame)
{
    if(!opened_ || !renderer_ || !texture_)
    {
        LOG_ERROR("SdlVideoOutput render called before open");
        return false;
    }

    if(frame.width != width_ || frame.height != height_)
    {
        LOG_ERROR("SdlVideoOutput frame size changed");
        return false;
    }

    if(frame.format != AV_PIX_FMT_YUV420P)
    {
        LOG_ERROR("SdlVideoOutput unsupported pixel format: " + std::to_string(frame.format));

        return false;
    }

    const int ret = SDL_UpdateYUVTexture(
        texture_.get(),
        nullptr,

        frame.data[0],
        frame.linesize[0],

        frame.data[1],
        frame.linesize[1],

        frame.data[2],
        frame.linesize[2]
    );

    if(ret != 0)
    {
        LOG_ERROR("SDL_UpdateYUVTexture failed: " + std::string(SDL_GetError()));

        return false;
    }

    if(SDL_RenderClear(renderer_.get()) != 0)
    {
        LOG_ERROR("SDL_RenderClear failed: " + std::string(SDL_GetError()));

        return false;
    }

    if(SDL_RenderCopy(renderer_.get(),texture_.get(),nullptr,nullptr) != 0)
    {
        LOG_ERROR("SDL_RenderCopy failed: " + std::string(SDL_GetError()));

        return false;
    }

    SDL_RenderPresent(renderer_.get());

    return true;
}

void SdlVideoOutput::close()
{
    texture_.reset();
    renderer_.reset();
    window_.reset();

    if(opened_)
    {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);

        LOG_INFO("SdlVideoOutput closed");
    }

    width_ = 0;
    height_ = 0;
    opened_ = false;
}