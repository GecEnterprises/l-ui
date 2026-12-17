#include "bitmap.hpp"

#include <SDL3_image/SDL_image.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace layerlive::ui::detail {
namespace {

float offset(Alignment alignment, float difference)
{
    switch (alignment) {
    case Alignment::Start: return 0.0f;
    case Alignment::Center: return difference * 0.5f;
    case Alignment::End: return difference;
    }
    return 0.0f;
}

ImagePlacement placeScaled(SDL_FPoint natural, SDL_FRect bounds, SDL_FPoint scale, const ImageStyle& style)
{
    const float width = natural.x * scale.x;
    const float height = natural.y * scale.y;
    const float x = bounds.x + offset(style.horizontalAlignment, bounds.w - width);
    const float y = bounds.y + offset(style.verticalAlignment, bounds.h - height);
    const float left = std::max(x, bounds.x);
    const float top = std::max(y, bounds.y);
    const float right = std::min(x + width, bounds.x + bounds.w);
    const float bottom = std::min(y + height, bounds.y + bounds.h);
    const SDL_FRect destination{left, top, right - left, bottom - top};

    // Crop the source to what is visible in the layout. This leaves the renderer's clip state alone.
    const float sourceLeft = std::clamp((left - x) / scale.x, 0.0f, natural.x);
    const float sourceTop = std::clamp((top - y) / scale.y, 0.0f, natural.y);
    const float sourceRight = std::clamp((right - x) / scale.x, sourceLeft, natural.x);
    const float sourceBottom = std::clamp((bottom - y) / scale.y, sourceTop, natural.y);
    return {{sourceLeft, sourceTop, sourceRight - sourceLeft, sourceBottom - sourceTop}, destination};
}

int filterStep(int sourceSize, float pixelsPerDestinationPixel)
{
    int step = 1;
    while (step <= sourceSize / 2 && static_cast<float>(step * 2) <= pixelsPerDestinationPixel) {
        step *= 2;
    }
    return step;
}

struct SurfaceLock {
    explicit SurfaceLock(SDL_Surface* surface) : value(surface) { check(SDL_LockSurface(value), "SDL_LockSurface"); }
    ~SurfaceLock() { SDL_UnlockSurface(value); }
    SDL_Surface* value;
};

struct SampleSpan {
    int first;
    int end;
    std::int64_t left;
    std::int64_t right;
    std::int64_t unitsPerPixel;

    std::uint64_t weight(int pixel) const
    {
        const auto begin = static_cast<std::int64_t>(pixel) * unitsPerPixel;
        return static_cast<std::uint64_t>(std::min(right, begin + unitsPerPixel) - std::max(left, begin));
    }
};

SampleSpan sampleSpan(int position, int sourceSize, int filteredSize)
{
    // Integer coverage gives odd-sized images the same uniform sample grid as even-sized images.
    const auto left = static_cast<std::int64_t>(position) * sourceSize;
    const auto right = left + sourceSize;
    return {static_cast<int>(left / filteredSize), static_cast<int>((right - 1) / filteredSize + 1),
            left, right, filteredSize};
}

void prefilterHalfSize(const SDL_Surface& pixels, SDL_Surface& filtered)
{
    for (int y = 0; y < filtered.h; ++y) {
        const auto* top = static_cast<const Uint8*>(pixels.pixels) + static_cast<std::size_t>(y) * 2 * pixels.pitch;
        const auto* bottom = top + pixels.pitch;
        auto* output = static_cast<Uint8*>(filtered.pixels) + static_cast<std::size_t>(y) * filtered.pitch;
        for (int x = 0; x < filtered.w; ++x, top += 8, bottom += 8, output += 4) {
            for (int channel = 0; channel < 4; ++channel) {
                const int sum = top[channel] + top[channel + 4] + bottom[channel] + bottom[channel + 4];
                output[channel] = static_cast<Uint8>((sum + 2) / 4);
            }
        }
    }
}

void prefilterAligned(const SDL_Surface& pixels, SDL_Surface& filtered, int stepX, int stepY)
{
    const auto area = static_cast<std::uint64_t>(stepX) * stepY;
    for (int y = 0; y < filtered.h; ++y) {
        auto* output = static_cast<Uint8*>(filtered.pixels) + static_cast<std::size_t>(y) * filtered.pitch;
        const auto* firstRow = static_cast<const Uint8*>(pixels.pixels)
            + static_cast<std::size_t>(y * stepY) * pixels.pitch;
        for (int x = 0; x < filtered.w; ++x, output += 4) {
            const auto* firstPixel = firstRow + static_cast<std::size_t>(x * stepX) * 4;
            std::array<std::uint64_t, 4> sum{};
            for (int sy = 0; sy < stepY; ++sy) {
                const auto* input = firstPixel + static_cast<std::size_t>(sy) * pixels.pitch;
                for (int sx = 0; sx < stepX; ++sx, input += 4) {
                    for (std::size_t c = 0; c < sum.size(); ++c) {
                        sum[c] += input[c];
                    }
                }
            }
            for (std::size_t c = 0; c < sum.size(); ++c) {
                output[c] = static_cast<Uint8>((sum[c] + area / 2) / area);
            }
        }
    }
}

Resource<SDL_Surface, SDL_DestroySurface> prefilter(SDL_Surface* pixels, int stepX, int stepY)
{
    const int width = (pixels->w - 1) / stepX + 1;
    const int height = (pixels->h - 1) / stepY + 1;
    Resource<SDL_Surface, SDL_DestroySurface> filtered(SDL_CreateSurface(width, height, SDL_PIXELFORMAT_RGBA32));
    check(filtered != nullptr, "SDL_CreateSurface (bitmap prefilter)");
    const SurfaceLock sourceLock(pixels);
    const SurfaceLock destinationLock(filtered.get());
    // Whole-pixel boxes give every sample equal weight.
    if (pixels->w % stepX == 0 && pixels->h % stepY == 0) {
        if (stepX == 2 && stepY == 2) prefilterHalfSize(*pixels, *filtered);
        else prefilterAligned(*pixels, *filtered, stepX, stepY);
        return filtered;
    }
    const auto area = static_cast<std::uint64_t>(pixels->w) * static_cast<std::uint64_t>(pixels->h);
    std::vector<SampleSpan> horizontalSpans;
    horizontalSpans.reserve(width);
    for (int x = 0; x < width; ++x) {
        horizontalSpans.push_back(sampleSpan(x, pixels->w, width));
    }

    for (int y = 0; y < height; ++y) {
        auto* output = static_cast<Uint8*>(filtered->pixels) + static_cast<std::size_t>(y) * filtered->pitch;
        const auto vertical = sampleSpan(y, pixels->h, height);
        for (int x = 0; x < width; ++x, output += 4) {
            const auto& horizontal = horizontalSpans[x];
            std::array<std::uint64_t, 4> weighted{};
            for (int sy = vertical.first; sy < vertical.end; ++sy) {
                const auto wy = vertical.weight(sy);
                const auto* input = static_cast<const Uint8*>(pixels->pixels)
                    + static_cast<std::size_t>(sy) * pixels->pitch + static_cast<std::size_t>(horizontal.first) * 4;
                for (int sx = horizontal.first; sx < horizontal.end; ++sx, input += 4) {
                    const auto coverage = horizontal.weight(sx) * wy;
                    for (std::size_t c = 0; c < weighted.size(); ++c) {
                        weighted[c] += input[c] * coverage;
                    }
                }
            }
            for (std::size_t c = 0; c < weighted.size(); ++c) {
                output[c] = static_cast<Uint8>((weighted[c] + area / 2) / area);
            }
        }
    }
    return filtered;
}

Resource<SDL_Texture, SDL_DestroyTexture> downsampleGpu(SDL_Renderer* renderer, SDL_Texture* source,
                                                        int width, int height)
{
    Resource<SDL_Texture, SDL_DestroyTexture> target(
        SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_TARGET, width, height));
    if (!target) return {};

    SDL_Texture* previousTarget = SDL_GetRenderTarget(renderer);
    if (!SDL_SetRenderTarget(renderer, target.get())) return {};

    SDL_BlendMode previousBlend = SDL_BLENDMODE_BLEND_PREMULTIPLIED;
    SDL_ScaleMode previousScale = SDL_SCALEMODE_LINEAR;
    SDL_GetTextureBlendMode(source, &previousBlend);
    SDL_GetTextureScaleMode(source, &previousScale);

    const bool ok = SDL_SetTextureBlendMode(source, SDL_BLENDMODE_NONE) &&
                    SDL_SetTextureScaleMode(source, SDL_SCALEMODE_LINEAR) &&
                    SDL_RenderTexture(renderer, source, nullptr, nullptr) &&
                    SDL_SetTextureBlendMode(target.get(), SDL_BLENDMODE_BLEND_PREMULTIPLIED) &&
                    SDL_SetTextureScaleMode(target.get(), SDL_SCALEMODE_LINEAR);

    SDL_SetTextureBlendMode(source, previousBlend);
    SDL_SetTextureScaleMode(source, previousScale);
    check(SDL_SetRenderTarget(renderer, previousTarget), "SDL_SetRenderTarget (restore)");
    if (!ok) return {};
    return target;
}

int log2Floor(int value)
{
    int shift = 0;
    while (value > 1) {
        value >>= 1;
        ++shift;
    }
    return shift;
}

} // namespace

bool sameSource(const BitmapSource& first, const BitmapSource& second)
{
    if (first.index() != second.index()) return false;
    if (const auto* asset = std::get_if<AssetView>(&first)) {
        const auto other = std::get<AssetView>(second);
        return asset->data == other.data && asset->size == other.size;
    }
    return std::get<std::string>(first) == std::get<std::string>(second);
}

SDL_FPoint imageSize(SDL_FPoint natural, WindowSize requested)
{
    if (requested.width < 0 || requested.height < 0) {
        throw std::invalid_argument("Image dimensions must be nonnegative.");
    }
    if (requested.width > 0) {
        const auto width = static_cast<float>(requested.width);
        const float height = requested.height > 0 ? static_cast<float>(requested.height) : width * natural.y / natural.x;
        return {width, height};
    }
    if (requested.height > 0) {
        const auto height = static_cast<float>(requested.height);
        return {height * natural.x / natural.y, height};
    }
    return natural;
}

ImagePlacement placeImage(SDL_FPoint natural, SDL_FRect bounds, const ImageStyle& style)
{
    if (natural.x <= 0 || natural.y <= 0 || bounds.w <= 0 || bounds.h <= 0) return {};
    const SDL_FPoint available{bounds.w / natural.x, bounds.h / natural.y};
    if (style.contentScale == ContentScale::FillBounds) {
        return placeScaled(natural, bounds, available, style);
    }

    const float fit = std::min(available.x, available.y);
    float scale = fit;
    switch (style.contentScale) {
    case ContentScale::Crop: scale = std::max(available.x, available.y); break;
    case ContentScale::Inside: scale = std::min(fit, 1.0f); break;
    case ContentScale::FillWidth: scale = available.x; break;
    case ContentScale::FillHeight: scale = available.y; break;
    case ContentScale::None: scale = 1.0f; break;
    case ContentScale::Fit:
    case ContentScale::FillBounds:
        break;
    }
    return placeScaled(natural, bounds, {scale, scale}, style);
}

Bitmap::Bitmap(const BitmapSource& source)
{
    Resource<SDL_Surface, SDL_DestroySurface> decoded;
    if (const auto* asset = std::get_if<AssetView>(&source)) {
        const Resource<SDL_IOStream, SDL_CloseIO> stream(asset->openIO());
        check(stream != nullptr, "Open embedded bitmap");
        decoded.reset(IMG_Load_IO(stream.get(), false));
    } else {
        decoded.reset(IMG_Load(std::get<std::string>(source).c_str()));
    }
    check(decoded != nullptr, "Decode bitmap");
    pixels_.reset(SDL_ConvertSurface(decoded.get(), SDL_PIXELFORMAT_RGBA32));
    check(pixels_ != nullptr, "Convert bitmap pixels to RGBA");
    // Both area prefiltering and the renderer's linear sampler need premultiplied PNG edges.
    check(SDL_PremultiplySurfaceAlpha(pixels_.get(), false), "Premultiply bitmap alpha");
    width_ = pixels_->w;
    height_ = pixels_->h;
}

SDL_FPoint Bitmap::size() const
{
    return {static_cast<float>(width_), static_cast<float>(height_)};
}

Bitmap::CachedTexture& Bitmap::ensureBase(SDL_Renderer* renderer)
{
    auto& base = textures_[{1, 1}];
    if (!base.texture) {
        base.texture.reset(SDL_CreateTextureFromSurface(renderer, pixels_.get()));
        check(base.texture != nullptr, "Upload bitmap texture");
        check(SDL_SetTextureBlendMode(base.texture.get(), SDL_BLENDMODE_BLEND_PREMULTIPLIED),
              "SDL_SetTextureBlendMode (bitmap)");
        base.scaleMode = SDL_SCALEMODE_LINEAR;
        check(SDL_SetTextureScaleMode(base.texture.get(), base.scaleMode), "SDL_SetTextureScaleMode");
    }
    return base;
}

void Bitmap::buildIsotropicPyramid(SDL_Renderer* renderer)
{
    if (pyramidBuilt_) return;
    auto& base = ensureBase(renderer);
    SDL_Texture* previousTexture = base.texture.get();
    Resource<SDL_Surface, SDL_DestroySurface> previousCpu;
    bool builtAnyGpu = false;

    for (int step = 2; step <= width_ / 2 && step <= height_ / 2; step *= 2) {
        const int targetW = (width_ - 1) / step + 1;
        const int targetH = (height_ - 1) / step + 1;
        auto& entry = textures_[{step, step}];
        if (entry.texture) {
            previousTexture = entry.texture.get();
            continue;
        }
        if (gpuMipSupported_) {
            entry.texture = downsampleGpu(renderer, previousTexture, targetW, targetH);
            if (entry.texture) {
                entry.scaleMode = SDL_SCALEMODE_LINEAR;
                previousTexture = entry.texture.get();
                builtAnyGpu = true;
                continue;
            }
            gpuMipSupported_ = false;
        }
        // Progressive CPU fallback: halve the previous surface when dimensions are even.
        SDL_Surface* sourceSurface = previousCpu ? previousCpu.get() : pixels_.get();
        Resource<SDL_Surface, SDL_DestroySurface> filtered;
        if (sourceSurface->w % 2 == 0 && sourceSurface->h % 2 == 0 &&
            (sourceSurface->w / 2) == targetW && (sourceSurface->h / 2) == targetH) {
            filtered = prefilter(sourceSurface, 2, 2);
        } else {
            filtered = prefilter(pixels_.get(), step, step);
        }
        entry.texture.reset(SDL_CreateTextureFromSurface(renderer, filtered.get()));
        check(entry.texture != nullptr, "Upload bitmap mip texture");
        check(SDL_SetTextureBlendMode(entry.texture.get(), SDL_BLENDMODE_BLEND_PREMULTIPLIED),
              "SDL_SetTextureBlendMode (bitmap)");
        entry.scaleMode = SDL_SCALEMODE_LINEAR;
        check(SDL_SetTextureScaleMode(entry.texture.get(), entry.scaleMode), "SDL_SetTextureScaleMode");
        previousTexture = entry.texture.get();
        previousCpu = std::move(filtered);
    }

    pyramidBuilt_ = true;
    if (gpuMipSupported_ && (builtAnyGpu || (width_ < 2 || height_ < 2))) {
        pixels_.reset();
    }
}

Bitmap::CachedTexture& Bitmap::ensureLevel(SDL_Renderer* renderer, int stepX, int stepY)
{
    if (auto it = textures_.find({stepX, stepY}); it != textures_.end() && it->second.texture) {
        return it->second;
    }
    if (stepX == 1 && stepY == 1) return ensureBase(renderer);

    const int parentX = stepX > 1 ? stepX / 2 : 1;
    const int parentY = stepY > 1 ? stepY / 2 : 1;
    auto& parent = ensureLevel(renderer, parentX, parentY);

    const int targetW = (width_ - 1) / stepX + 1;
    const int targetH = (height_ - 1) / stepY + 1;
    auto& entry = textures_[{stepX, stepY}];

    if (gpuMipSupported_) {
        entry.texture = downsampleGpu(renderer, parent.texture.get(), targetW, targetH);
        if (entry.texture) {
            entry.scaleMode = SDL_SCALEMODE_LINEAR;
            return entry;
        }
        gpuMipSupported_ = false;
    }

    check(pixels_ != nullptr, "Bitmap CPU fallback surface missing");
    Resource<SDL_Surface, SDL_DestroySurface> filtered = prefilter(pixels_.get(), stepX, stepY);
    entry.texture.reset(SDL_CreateTextureFromSurface(renderer, filtered.get()));
    check(entry.texture != nullptr, "Upload bitmap texture");
    check(SDL_SetTextureBlendMode(entry.texture.get(), SDL_BLENDMODE_BLEND_PREMULTIPLIED),
          "SDL_SetTextureBlendMode (bitmap)");
    entry.scaleMode = SDL_SCALEMODE_LINEAR;
    check(SDL_SetTextureScaleMode(entry.texture.get(), entry.scaleMode), "SDL_SetTextureScaleMode");
    return entry;
}

Bitmap::CachedTexture* Bitmap::findClosestCached(int stepX, int stepY)
{
    const int targetLogX = log2Floor(stepX);
    const int targetLogY = log2Floor(stepY);
    CachedTexture* best = nullptr;
    int bestScore = std::numeric_limits<int>::max();
    for (auto& [key, entry] : textures_) {
        if (!entry.texture) continue;
        const int dx = log2Floor(key.first) - targetLogX;
        const int dy = log2Floor(key.second) - targetLogY;
        // Prefer slightly higher-resolution levels (dx <= 0, dy <= 0) on ties.
        const int score = (std::abs(dx) + std::abs(dy)) * 4 + (dx > 0 ? 1 : 0) + (dy > 0 ? 1 : 0);
        if (score < bestScore) {
            bestScore = score;
            best = &entry;
        }
    }
    return best;
}

bool Bitmap::draw(SDL_Renderer* renderer, const ImagePlacement& placement, ImageSampling sampling, bool deferBuild,
                  double degrees, Uint8 opacity)
{
    const auto& target = placement.destination;
    if (target.w <= 0 || target.h <= 0 || placement.source.w <= 0 || placement.source.h <= 0) return false;

    const auto image = size();
    const int stepX = sampling == ImageSampling::Antialias ? filterStep(width_, placement.source.w / target.w) : 1;
    const int stepY = sampling == ImageSampling::Antialias ? filterStep(height_, placement.source.h / target.h) : 1;

    bool approximate = false;
    CachedTexture* chosen = nullptr;

    if (auto it = textures_.find({stepX, stepY}); it != textures_.end() && it->second.texture) {
        chosen = &it->second;
    } else if (deferBuild && !textures_.empty()) {
        chosen = findClosestCached(stepX, stepY);
        approximate = true;
    } else {
        if (sampling == ImageSampling::Antialias && !pyramidBuilt_) {
            buildIsotropicPyramid(renderer);
        }
        chosen = &ensureLevel(renderer, stepX, stepY);
    }

    const auto scale = sampling == ImageSampling::Nearest ? SDL_SCALEMODE_NEAREST : SDL_SCALEMODE_LINEAR;
    if (chosen->scaleMode != scale) {
        check(SDL_SetTextureScaleMode(chosen->texture.get(), scale), "SDL_SetTextureScaleMode");
        chosen->scaleMode = scale;
    }

    const float xRatio = static_cast<float>(chosen->texture->w) / image.x;
    const float yRatio = static_cast<float>(chosen->texture->h) / image.y;
    const auto& source = placement.source;
    const SDL_FRect scaledSource{source.x * xRatio, source.y * yRatio, source.w * xRatio, source.h * yRatio};
    auto* texture = chosen->texture.get();
    // Premultiplied pixels require matching RGB and alpha modulation.
    if (opacity != 255) {
        SDL_SetTextureColorMod(texture, opacity, opacity, opacity);
        SDL_SetTextureAlphaMod(texture, opacity);
    }
    const bool rendered = SDL_RenderTextureRotated(renderer, texture, &scaledSource, &target,
                                                   degrees, nullptr, SDL_FLIP_NONE);
    if (opacity != 255) {
        SDL_SetTextureColorMod(texture, 255, 255, 255);
        SDL_SetTextureAlphaMod(texture, 255);
    }
    check(rendered, "SDL_RenderTextureRotated (bitmap)");
    return approximate;
}

} // namespace layerlive::ui::detail
