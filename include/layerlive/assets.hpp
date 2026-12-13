#pragma once

#include <SDL3/SDL_iostream.h>

#include <cstddef>
#include <string_view>

namespace layerlive::ui {

// A non-owning view. Generated bundle data lives for the lifetime of the executable.
struct AssetView {
    const void* data = nullptr;
    std::size_t size = 0;

    explicit operator bool() const noexcept { return data != nullptr; }

    std::string_view text() const noexcept
    {
        return data ? std::string_view(static_cast<const char*>(data), size) : std::string_view{};
    }

    // A fresh read-only stream for a nonempty asset. The caller owns the returned stream.
    SDL_IOStream* openIO() const
    {
        return SDL_IOFromConstMem(data, size);
    }
};

struct AssetEntry {
    std::string_view name;
    AssetView bytes;
};

class AssetBundle {
public:
    constexpr AssetBundle(const AssetEntry* entries, std::size_t count) noexcept
        : entries_(entries), count_(count) {}

    AssetView find(std::string_view name) const noexcept
    {
        for (std::size_t i = 0; i < count_; ++i) {
            if (entries_[i].name == name) return entries_[i].bytes;
        }
        return {};
    }

private:
    const AssetEntry* entries_;
    std::size_t count_;
};

} // namespace layerlive::ui
