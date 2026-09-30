#pragma once

#include "Video/VideoOutput.h"

#include <SDL2/SDL.h>
#include <memory>

struct SdlWindowDeleter
{
    void operator()(SDL_Window* window) const
    {
        if(window)
        {
            SDL_DestroyWindow(window);
        }
    }
};
using SdlWindowPtr = std::unique_ptr<SDL_Window, SdlWindowDeleter>;

struct SdlRendererDeleter
{
    void operator()(SDL_Renderer* renderer) const
    {
        if(renderer)
        {
            SDL_DestroyRenderer(renderer);
        }
    }
};
using SdlRendererPtr = std::unique_ptr<SDL_Renderer, SdlRendererDeleter>;

struct SdlTextureDeleter
{
    void operator()(SDL_Texture* texture) const
    {
        if(texture)
        {
            SDL_DestroyTexture(texture);
        }
    }
};
using SdlTexturePtr = std::unique_ptr<SDL_Texture, SdlTextureDeleter>;




class SdlVideoOutput : public VideoOutput
{
public:
    SdlVideoOutput();

    ~SdlVideoOutput() override;

    bool open(int width, int height) override;

    bool render(const AVFrame& frame) override;

    void close() override;

private:
    SdlWindowPtr window_;

    SdlRendererPtr renderer_;

    SdlTexturePtr texture_;

    int width_ = 0;

    int height_ = 0;

    bool opened_ = false;
};