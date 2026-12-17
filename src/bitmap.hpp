#pragma once

#include <layerlive/ui.hpp>

#include <SDL3/SDL_render.h>

#include "sdl.hpp"

#include <map>
#include <variant>

namespace layerlive::ui::detail {

using BitmapSource = std::variant<AssetView, std::string>;

struct ImagePlacement {
    SDL_FRect source{};
    SDL_FRect destination{};
};

bool sameSource(const BitmapSource& first, const BitmapSource& second);
SDL_FPoint imageSize(SDL_FPoint natural, WindowSize requested);
ImagePlacement placeImage(SDL_FPoint natural, SDL_FRect bounds, const ImageStyle& style);

class Bitmap {
public:
    explicit Bitmap(const BitmapSource& source);
    SDL_FPoint size() const;
    // Returns true when deferBuild used an approximate cached level that should be refined once idle.
    bool draw(SDL_Renderer* renderer, const ImagePlacement& placement, ImageSampling sampling,
              bool deferBuild = false, double degrees = 0, Uint8 opacity = 255);

private:
    struct CachedTexture {
        Resource<SDL_Texture, SDL_DestroyTexture> texture;
        SDL_ScaleMode scaleMode = SDL_SCALEMODE_LINEAR;
    };

    CachedTexture& ensureBase(SDL_Renderer* renderer);
    void buildIsotropicPyramid(SDL_Renderer* renderer);
    CachedTexture& ensureLevel(SDL_Renderer* renderer, int stepX, int stepY);
    CachedTexture* findClosestCached(int stepX, int stepY);

    int width_ = 0;
    int height_ = 0;
    Resource<SDL_Surface, SDL_DestroySurface> pixels_;
    std::map<std::pair<int, int>, CachedTexture> textures_;
    bool gpuMipSupported_ = true;
    bool pyramidBuilt_ = false;
};

} // namespace layerlive::ui::detail
