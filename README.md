# l-ui

A C++17 UI library that runs on top of SDL3. Works with Vulkan, SDL, OpenGL, and DirectX 11.

## Usage with CMake (`FetchContent`)

```cmake
include(FetchContent)

FetchContent_Declare(
    l_ui
    GIT_REPOSITORY https://github.com/gecenterprises/l-ui.git
    GIT_TAG        main
)
FetchContent_MakeAvailable(l_ui)

target_link_libraries(your_target PRIVATE l-ui::ui)
```

`l-ui` expects `SDL3::SDL3`, `SDL3_ttf::SDL3_ttf`, and `SDL3_image::SDL3_image` to be available (either via `FetchContent` beforehand or `find_package`).

It also provides `layerlive::ui` as a compatibility alias and `layerlive_embed_assets(...)` for embedding static font/image/binary assets into C++ targets.
