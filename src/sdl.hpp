#pragma once

#include <SDL3/SDL_error.h>

#include <memory>
#include <stdexcept>
#include <string>

namespace layerlive::ui::detail {

template<class T, auto Destroy>
struct Deleter {
    void operator()(T* value) const { Destroy(value); }
};

template<class T, auto Destroy>
using Resource = std::unique_ptr<T, Deleter<T, Destroy>>;

inline void check(bool success, const char* operation)
{
    if (!success) throw std::runtime_error(std::string(operation) + " failed: " + SDL_GetError());
}

} // namespace layerlive::ui::detail
