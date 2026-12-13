#include <layerlive/ui.hpp>
#include <layerlive_assets/TestAssets.hpp>

#include "bitmap.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include <array>
#include <cmath>
#include <stdexcept>

namespace ui = layerlive::ui;

namespace {

void expect(bool passed, const char* message)
{
    if (!passed) throw std::runtime_error(message);
}

void pointer(ui::Window& window, Uint32 type, float x, float y, Uint8 button = SDL_BUTTON_LEFT)
{
    SDL_Event event{};
    event.type = type;
    event.button.windowID = window.id();
    event.button.button = button;
    event.button.x = x;
    event.button.y = y;
    window.handleEvent(event);
    window.update();
}

void key(ui::Window& window, SDL_Keycode code, SDL_Keymod modifiers = 0, bool repeat = false)
{
    SDL_Event event{};
    event.type = SDL_EVENT_KEY_DOWN;
    event.key.windowID = window.id();
    event.key.key = code;
    event.key.mod = modifiers;
    event.key.repeat = repeat;
    window.handleEvent(event);
    window.update();
}

void pointerMotion(ui::Window& window, float x, float y, bool update = true)
{
    SDL_Event event{};
    event.type = SDL_EVENT_MOUSE_MOTION;
    event.motion.windowID = window.id();
    event.motion.x = x;
    event.motion.y = y;
    window.handleEvent(event);
    if (update) window.update();
}

void textInput(ui::Window& window, const char* text)
{
    SDL_Event event{};
    event.type = SDL_EVENT_TEXT_INPUT;
    event.text.windowID = window.id();
    event.text.text = text;
    window.handleEvent(event);
    window.update();
}

void click(ui::Window& window, float x, float y)
{
    pointer(window, SDL_EVENT_MOUSE_BUTTON_DOWN, x, y);
    pointer(window, SDL_EVENT_MOUSE_BUTTON_UP, x, y);
}

void testCounter(ui::Window& window)
{
    const ui::MutableState count{0};
    const ui::MutableState unrelated{0};
    int compositions = 0;
    int displayedCount = -1;
    window.setContent([&](ui::Composer& root) {
        ++compositions;
        displayedCount = count.get();
        root.Column({}, [&](ui::Composer& column) {
            column.Button("increment", std::to_string(displayedCount), [count] {
                count.update([](int value) { return value + 1; });
            });
        });
    });
    window.update();
    expect(displayedCount == 0 && compositions == 1, "Initial state must render once");

    unrelated.set(1);
    count.set(0);
    window.update();
    expect(compositions == 1, "Unrelated and equal writes must not recompose");

    pointer(window, SDL_EVENT_MOUSE_BUTTON_DOWN, 200, 120);
    pointer(window, SDL_EVENT_MOUSE_BUTTON_UP, 0, 0);
    expect(count.get() == 0, "Releasing outside the original button must cancel activation");
    click(window, 200, 120);
    expect(count.get() == 1 && displayedCount == 1, "Pointer click must write state and update the label");

    key(window, SDLK_SPACE, 0, true);
    expect(count.get() == 1, "Key repeats must not activate a button");
    key(window, SDLK_SPACE);
    expect(count.get() == 2 && displayedCount == 2, "Recomposition must preserve keyboard focus by ID");

    count.set(42);
    window.update();
    expect(displayedCount == 42, "An app-side write must update the next frame without replacing content");

    expect(SDL_SetWindowSize(SDL_GetWindowFromID(window.id()), 540, 320), "SDL_SetWindowSize failed");
    SDL_Event resize{};
    resize.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
    resize.window.windowID = window.id();
    window.handleEvent(resize);
    window.update();
    click(window, 270, 160);
    expect(count.get() == 43 && displayedCount == 43, "Button hit testing must follow layout after resize");

    window.setContent({});
    window.update();
}

void testNestedCentering(ui::Window& window)
{
    const ui::MutableState neighborWidth{102};
    int clicks = 0;
    window.setContent([&](ui::Composer& root) {
        root.Column({0}, [&](ui::Composer& column) {
            column.Column({0}, [&](ui::Composer& group) {
                ui::ButtonStyle fixed;
                fixed.minWidth = 100;
                fixed.horizontalPadding = 10;
                group.Button("centered", "Count", [&] { ++clicks; }, fixed);
                auto neighbor = fixed;
                neighbor.minWidth = neighborWidth.get();
                group.Button("varying", "1", [] {}, neighbor);
            });
            column.Button("wide", "Wide", [] {});
        });
    });
    window.update();

    // The rightmost visible pixel of the 100px button in the 540px window.
    click(window, 319.5f, 115);
    expect(clicks == 1, "Nested centered button must use its expected right edge");
    neighborWidth.set(103);
    window.update();
    click(window, 319.5f, 115);
    expect(clicks == 2, "Changing a sibling width by one pixel must preserve the centered edge");
    window.setContent({});
    window.update();
}

void testLinearLayout(ui::Window& window)
{
    int activated = 0;
    window.setContent([&](ui::Composer& root) {
        root.LinearLayout(ui::Orientation::Horizontal, {16, 9, ui::Alignment::End},
            [&](ui::Composer& row) {
                ui::ButtonStyle left;
                left.minWidth = 100;
                left.verticalPadding = 9;
                row.Button("left", "Left", [&] { activated = 1; }, left);
                auto right = left;
                right.minWidth = 124;
                right.verticalPadding = 18;
                row.Button("right", "Right", [&] { activated = 2; }, right);
            });
    });
    window.update();

    click(window, 200, 160);
    expect(activated == 1, "A row must place its first child on the left");
    click(window, 328, 160);
    expect(activated == 2, "A row must place its second child on the right");
    activated = 0;
    click(window, 258, 160);
    expect(activated == 0, "Row spacing must leave a gap between click targets");
    click(window, 200, 140);
    expect(activated == 0, "End alignment must bottom-align the shorter child");
    click(window, 328, 140);
    expect(activated == 2, "The taller child must retain its natural height");
    window.setContent({});
    window.update();
}

void testFocusAndDependencies(ui::Window& window)
{
    const ui::MutableState showSecond{true};
    const ui::MutableState firstValue{1};
    const ui::MutableState secondValue{2};
    int clicked = 0;
    int compositions = 0;
    window.setContent([&](ui::Composer& root) {
        ++compositions;
        root.Text(std::to_string(firstValue.get()));
        root.Button("first", "First", [&] { clicked = 1; });
        if (showSecond.get()) {
            root.Button("second", std::to_string(secondValue.get()), [&] { clicked = 2; });
        }
    });
    window.update();
    key(window, SDLK_TAB, SDL_KMOD_SHIFT);
    key(window, SDLK_RETURN);
    expect(clicked == 2, "Shift+Tab must focus the last button");
    key(window, SDLK_TAB);
    key(window, SDLK_RETURN);
    expect(clicked == 1, "Tab must wrap focus to the first button");
    key(window, SDLK_TAB);

    showSecond.set(false);
    window.update();
    const int afterRemoval = compositions;
    secondValue.set(32);
    window.update();
    clicked = 0;
    key(window, SDLK_RETURN);
    expect(clicked == 0, "A removed button must lose focus");
    expect(compositions == afterRemoval, "State no longer read by content must stop causing recomposition");
    firstValue.set(12);
    window.update();
    expect(compositions == afterRemoval + 1, "State still in use must cause recomposition");

    window.setContent({});
    window.update();
}

void testAppEventLoop(ui::Window& window)
{
    const ui::MutableState count{5};
    int displayedCount = -1;
    window.setContent([&](ui::Composer& root) {
        displayedCount = count.get();
        root.Text(std::to_string(displayedCount));
    });

    SDL_Event reset{};
    reset.type = SDL_EVENT_KEY_DOWN;
    reset.key.windowID = window.id();
    reset.key.key = SDLK_R;
    expect(SDL_PushEvent(&reset), "Could not queue the app reset event");
    SDL_Event quit{};
    quit.type = SDL_EVENT_QUIT;
    expect(SDL_PushEvent(&quit), "Could not queue the quit event");
    window.run([&](const SDL_Event& event) {
        if (event.type == SDL_EVENT_KEY_DOWN && event.key.windowID == window.id() && event.key.key == SDLK_R) {
            count.set(0);
        }
    });
    expect(displayedCount == 0 && !window.isOpen(), "App event handler must refresh the shared state before exit");
}

void testSvgIcons(ui::Window& window, ui::AssetView plus)
{
    expect(static_cast<bool>(plus), "Missing embedded SVG");
    int clicks = 0;
    window.setContent([&](ui::Composer& root) {
        root.Column({8}, [&](ui::Composer& group) {
            group.Icon({plus, 24, {255, 255, 255, 255}});
            ui::ButtonStyle button;
            button.leadingIcon = {plus, 24, button.label.color};
            button.horizontalPadding = 0;
            button.verticalPadding = 0;
            button.minWidth = 0;
            group.Button("icon-button", "", [&] { ++clicks; }, button);
        });
    });
    window.update();
    click(window, 270, 144);
    expect(clicks == 0, "A standalone icon must occupy layout space without a click target");
    click(window, 270, 176);
    expect(clicks == 1, "An icon-only button must use its icon dimensions for hit testing");
    window.setContent({});
    window.update();
}

void testEmbeddedBytes(const ui::AssetBundle& bundle)
{
    const auto bytes = bundle.find("modules/ui/tests/assets/sample bytes.bin");
    constexpr std::array<unsigned char, 8> original{0x00, 0x41, 0xFF, 0x0A, 0x00, 0x20, 0x7F, 0x80};
    expect(bytes && bytes.size == original.size(), "Expected the embedded asset with a space in its name");
    expect(bytes.text().size() == bytes.size, "Asset text views must preserve embedded zero bytes");
    expect(!bundle.find("missing.bin"), "Looking up a missing asset must return an empty view");
    const auto emptyFile = bundle.find("modules/ui/tests/assets/empty.bin");
    expect(emptyFile && emptyFile.size == 0, "An embedded zero-byte file must be distinguishable from a missing file");

    using Stream = std::unique_ptr<SDL_IOStream, decltype(&SDL_CloseIO)>;
    const Stream reader(bytes.openIO(), SDL_CloseIO);
    const Stream secondReader(bytes.openIO(), SDL_CloseIO);
    expect(reader && secondReader, "Embedded bytes must be readable through SDL IO");
    std::array<unsigned char, original.size()> read{};
    expect(SDL_ReadIO(reader.get(), read.data(), read.size()) == read.size() && read == original,
           "The embedded stream must return the original binary bytes");
    expect(SDL_TellIO(secondReader.get()) == 0, "Each embedded stream must have its own cursor");
    expect(SDL_SeekIO(reader.get(), 2, SDL_IO_SEEK_SET) == 2, "Embedded streams must support seeking");
    expect(SDL_ReadIO(reader.get(), read.data(), 1) == 1 && read[0] == original[2],
           "Seek must move to the requested byte");
}

void expectRect(SDL_FRect actual, SDL_FRect expected, const char* message)
{
    constexpr float margin = 0.01f;
    expect(std::abs(actual.x - expected.x) < margin && std::abs(actual.y - expected.y) < margin &&
           std::abs(actual.w - expected.w) < margin && std::abs(actual.h - expected.h) < margin, message);
}

void testContentScale()
{
    const SDL_FPoint natural{200, 100};
    const SDL_FRect bounds{10, 20, 100, 100};
    ui::ImageStyle style;
    const auto place = [&] { return ui::detail::placeImage(natural, bounds, style); };

    expectRect(place().destination, {10, 45, 100, 50}, "Fit must letterbox without changing the aspect ratio");
    expectRect(place().source, {0, 0, 200, 100}, "Fit must show the entire bitmap");
    style.contentScale = ui::ContentScale::Cover;
    expectRect(place().destination, bounds, "Cover must fill the viewport");
    expectRect(place().source, {50, 0, 100, 100}, "Cover must crop the center of a wide image");
    style.horizontalAlignment = ui::Alignment::End;
    expectRect(place().source, {100, 0, 100, 100}, "Cover must support alignment to the right source edge");
    style.contentScale = ui::ContentScale::Stretch;
    expectRect(place().source, {0, 0, 200, 100}, "Stretch must use the entire bitmap");
    expectRect(place().destination, bounds, "Stretch must scale both axes independently");
    style.contentScale = ui::ContentScale::FillWidth;
    expectRect(place().destination, {10, 45, 100, 50}, "FillWidth must retain the aspect ratio");
    style.contentScale = ui::ContentScale::FillHeight;
    expectRect(place().source, {100, 0, 100, 100}, "FillHeight must honor alignment when cropped");

    style.contentScale = ui::ContentScale::Inside;
    auto placement = ui::detail::placeImage({40, 20}, bounds, style);
    expectRect(placement.destination, {70, 60, 40, 20}, "Inside must avoid magnifying small content");
    style.contentScale = ui::ContentScale::None;
    auto unscaled = ui::detail::placeImage(natural, bounds, style);
    expectRect(unscaled.source, {100, 0, 100, 100}, "None must crop rather than shrink oversized content");
    const auto measured = ui::detail::imageSize(natural, {120, 0});
    expect(measured.x == 120 && measured.y == 60, "One explicit axis must derive the other using the intrinsic ratio");
}

using Capture = std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)>;

std::array<Uint8, 3> readRgb(SDL_Surface* surface, int x, int y)
{
    std::array<Uint8, 3> rgb{};
    expect(SDL_ReadSurfacePixel(surface, x, y, &rgb[0], &rgb[1], &rgb[2], nullptr), "Could not read bitmap pixel");
    return rgb;
}

void testBitmapSampling(SDL_Renderer* renderer, const ui::AssetBundle& assets)
{
    ui::detail::Bitmap png(assets.find("assets/images/sampling-grid.png"));
    ui::detail::Bitmap jpeg(assets.find("assets/images/jupiter.jpg"));
    expect(png.size().x == 192 && png.size().y == 128, "Embedded RGBA PNG must decode at its natural dimensions");
    expect(jpeg.size().x == 1280 && jpeg.size().y == 1280, "Embedded JPEG must decode at its natural dimensions");
    using Texture = std::unique_ptr<SDL_Texture, decltype(&SDL_DestroyTexture)>;
    const Texture target(SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET, 96, 64),
                         SDL_DestroyTexture);
    expect(target && SDL_SetRenderTarget(renderer, target.get()), "Could not set up bitmap readback target");
    const auto draw = [&](ui::ImageSampling sampling) {
        expect(SDL_SetRenderDrawColor(renderer, 10, 20, 30, 255) && SDL_RenderClear(renderer),
               "Could not clear bitmap readback target");
        png.draw(renderer, {{0, 0, 192, 128}, {0, 0, 96, 64}}, sampling);
        Capture image(SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface);
        expect(image != nullptr, "Could not read back the PNG");
        return image;
    };

    const auto nearest = draw(ui::ImageSampling::Nearest);
    const auto antialias = draw(ui::ImageSampling::Antialias);
    const auto nearestRgb = readRgb(nearest.get(), 10, 10);
    const auto filteredRgb = readRgb(antialias.get(), 10, 10);
    expect(nearestRgb[0] < 35 || nearestRgb[0] > 220, "Nearest must retain individual checkerboard pixels");
    expect(std::abs(static_cast<int>(filteredRgb[0]) - 126) <= 2 &&
           std::abs(static_cast<int>(filteredRgb[1]) - 133) <= 2 &&
           std::abs(static_cast<int>(filteredRgb[2]) - 145) <= 2,
           "Antialias must average the minified checkerboard");
    expect(readRgb(antialias.get(), 0, 0) == std::array<Uint8, 3>{10, 20, 30},
           "The original backdrop must show through transparent PNG pixels");

    // Anisotropic stretch during an active resize should reuse a cached mip and request refinement.
    const ui::detail::ImagePlacement stretch{{0, 0, 192, 128}, {0, 0, 24, 128}};
    expect(png.draw(renderer, stretch, ui::ImageSampling::Antialias, true),
           "Deferred anisotropic draw must report that refinement is needed");
    expect(!png.draw(renderer, stretch, ui::ImageSampling::Antialias, false),
           "Settled anisotropic draw must build the exact mip level");
    expect(!png.draw(renderer, stretch, ui::ImageSampling::Antialias, true),
           "Cached anisotropic mip must be reused even when deferBuild is set");

    expect(SDL_SetRenderTarget(renderer, nullptr), "Could not restore the window render target");
}

void testResponsiveImage(ui::Window& window, ui::AssetView png)
{
    auto* renderer = SDL_GetRenderer(SDL_GetWindowFromID(window.id()));
    // Drawing a frame sets the render color. Use a marker to detect redundant presents.
    const auto markRenderer = [&] {
        expect(SDL_SetRenderDrawColor(renderer, 1, 2, 3, 4), "Could not mark the render color");
    };
    const auto frameWasDrawn = [&] {
        Uint8 red = 0, green = 0, blue = 0, alpha = 0;
        expect(SDL_GetRenderDrawColor(renderer, &red, &green, &blue, &alpha), "Could not read the render color");
        return red != 1 || green != 2 || blue != 3 || alpha != 4;
    };
    ui::WindowSize seen;
    int compositions = 0;
    window.setContent([&](ui::Composer& root) {
        seen = window.size();
        ++compositions;
        ui::ImageStyle image;
        image.width = seen.width - 40;
        image.height = seen.height - 40;
        root.Image(png, image);
    });
    window.update();
    const int before = compositions;
    window.resize(620, 360);
    expect(SDL_SyncWindow(SDL_GetWindowFromID(window.id())), "Could not synchronize window size");
    SDL_Event expose{};
    expose.type = SDL_EVENT_WINDOW_EXPOSED;
    expose.window.windowID = window.id();
    markRenderer();
    expect(SDL_PushEvent(&expose), "Could not send a resize expose");
    expect(frameWasDrawn(), "A resize expose must draw while the native loop is active");
    expect(seen == ui::WindowSize{620, 360} && compositions > before,
           "A composition that reads window size must update its image after resizing");
    const int after = compositions;
    markRenderer();
    window.handleEvent(expose);
    window.update();
    expect(!frameWasDrawn(), "The queued expose must reuse the frame already drawn during resize");

    SDL_Event repaint = expose;
    repaint.window.timestamp = 0;
    expect(SDL_PushEvent(&repaint), "Could not send a same-size expose");
    window.handleEvent(repaint);
    window.update();
    expect(frameWasDrawn(), "A new expose must still repaint at the same size");
    expect(compositions == after, "Repeated reads of the same size must not recompose content");
    window.setContent({});
    window.update();
}

void testImageLayoutOnResize(ui::Window& window, ui::AssetView png)
{
    int compositions = 0;
    int measurements = 0;
    int clicks = 0;
    ui::WindowSize measured;
    window.setContent([&](ui::Composer& root) {
        ++compositions;
        root.Column({0}, [&](ui::Composer& column) {
            ui::ImageStyle image;
            image.sizeForWindow = [&](ui::WindowSize size) {
                ++measurements;
                measured = size;
                return ui::WindowSize{size.width - 40, size.height - 100};
            };
            column.Image(png, image);
            ui::ButtonStyle button;
            button.verticalPadding = 10;
            column.Button("below", "", [&] { ++clicks; }, button);
        });
    });
    window.update();
    const auto initial = window.size();
    click(window, initial.width / 2.0f, initial.height - 50.0f);
    expect(clicks == 1, "The button must sit below the window-sized image");
    const int before = measurements;

    window.resize(initial.width + 80, initial.height + 60);
    expect(SDL_SyncWindow(SDL_GetWindowFromID(window.id())), "Could not synchronize the image layout test");
    window.update();
    expect(measured == window.size() && measurements > before, "Image layout must see the new drawable size");
    expect(compositions == 1, "Resizing a window-sized image must reuse its composition");
    const int after = measurements;
    click(window, measured.width / 2.0f, initial.height - 50.0f);
    click(window, measured.width / 2.0f, measured.height - 50.0f);
    expect(clicks == 2, "The button's hit target must move with the resized image");
    expect(measurements == after, "Repainting button state must reuse the current layout");

    window.setContent({});
    window.update();
}

void testTextFieldAndSlider(ui::Window& window)
{
    const ui::MutableState text{std::string("Note")};
    const ui::MutableState level{20.0f};
    std::string renderedText;
    float renderedLevel = -1.0f;

    window.setContent([&](ui::Composer& root) {
        renderedText = text.get();
        renderedLevel = level.get();
        root.Column({12}, [&](ui::Composer& col) {
            ui::TextFieldStyle fieldStyle;
            fieldStyle.width = 200;
            fieldStyle.placeholderText = "Name";
            col.TextField("text-input", text, fieldStyle);

            ui::SliderStyle sliderStyle;
            sliderStyle.width = 220;
            sliderStyle.height = 28;
            sliderStyle.thumbRadius = 10;
            sliderStyle.step = 10.0f;
            col.Slider("level-slider", level, 0.0f, 100.0f, sliderStyle);

            col.Button("done", "Done", [] {});
        });
    });
    window.update();
    expect(!window.wantsTextInput(), "Text input must be inactive before focusing a TextField");

    // Focus the TextField via Tab and edit text.
    key(window, SDLK_TAB);
    expect(window.wantsTextInput(), "Focusing a TextField must enable text input");
    textInput(window, " A");
    expect(text.get() == "Note A" && renderedText == "Note A", "Text input must append to MutableState");

    key(window, SDLK_BACKSPACE);
    expect(text.get() == "Note ", "Backspace must remove the character before the caret");

    key(window, SDLK_LEFT);
    textInput(window, "X");
    expect(text.get() == "NoteX ", "Left arrow must move caret inside the string");

    key(window, SDLK_A, SDL_KMOD_CTRL);
    textInput(window, "Live");
    expect(text.get() == "Live", "Ctrl+A followed by text input must replace the whole value");

    // Bidirectional app -> UI sync.
    text.set("Sync");
    window.update();
    expect(renderedText == "Sync", "External MutableState write must update the TextField");
    textInput(window, "!");
    expect(text.get() == "Sync!", "Caret must remain valid after external MutableState updates");

    // Tab to the Slider (text input should turn off) and test keyboard scrubbing.
    key(window, SDLK_TAB);
    expect(!window.wantsTextInput(), "Tabbing from TextField to Slider must disable text input");
    key(window, SDLK_RIGHT);
    expect(std::abs(level.get() - 30.0f) < 0.01f && std::abs(renderedLevel - 30.0f) < 0.01f,
           "Right arrow on stepped slider must increment by step");
    key(window, SDLK_END);
    expect(std::abs(level.get() - 100.0f) < 0.01f, "End key must jump slider to maxValue");
    key(window, SDLK_HOME);
    expect(std::abs(level.get() - 0.0f) < 0.01f, "Home key must jump slider to minValue");

    // Bidirectional app -> UI sync on Slider, then pointer drag.
    level.set(50.0f);
    window.update();
    expect(std::abs(renderedLevel - 50.0f) < 0.01f, "External MutableState write must update the Slider");

    const auto winSize = window.size();
    const float centerX = winSize.width / 2.0f;
    const float sliderY = winSize.height / 2.0f;
    // Track spans [centerX - 100, centerX + 100] (width 220, thumbRadius 10).
    pointer(window, SDL_EVENT_MOUSE_BUTTON_DOWN, centerX + 60.0f, sliderY);
    expect(std::abs(level.get() - 80.0f) < 0.01f, "Clicking slider track must update value to pointer position");
    // Dragging outside vertical bounds while held must keep tracking.
    pointerMotion(window, centerX - 60.0f, sliderY + 80.0f);
    expect(std::abs(level.get() - 20.0f) < 0.01f, "Dragging slider must track pointer even outside vertical bounds");
    pointer(window, SDL_EVENT_MOUSE_BUTTON_UP, centerX - 60.0f, sliderY + 80.0f);

    window.setContent({});
    window.update();
}

void testColorScheme(ui::Window& window)
{
    const auto olive = ui::hexColor(0x28301C);
    expect(olive.r == 0x28 && olive.g == 0x30 && olive.b == 0x1C && olive.a == 0xFF,
           "hexColor must unpack RGB channels with full alpha");

    ui::ColorScheme custom = ui::ColorScheme::dark();
    custom.background = ui::hexColor(0x28301C);
    custom.surface = ui::hexColor(0x323D25);
    custom.primary = ui::hexColor(0x9A7E3B);
    custom.onBackground = ui::hexColor(0xD2CF9A);

    const ui::MutableState theme{ui::ColorScheme::dark()};
    SDL_Color outerPrimary{};
    SDL_Color innerPrimary{};
    SDL_Color afterPrimary{};

    window.setContent([&](ui::Composer& root) {
        const auto active = theme.get();
        root.Theme(active, [&](ui::Composer& themed) {
            outerPrimary = themed.colors().primary;
            themed.Text("Outer");
            themed.Theme(ui::ColorScheme::light(), [&](ui::Composer& nested) {
                innerPrimary = nested.colors().primary;
                nested.Button("nested", "Nested", [] {});
            });
            afterPrimary = themed.colors().primary;
        });
    });
    window.update();
    expect(outerPrimary.r == ui::ColorScheme::dark().primary.r &&
           innerPrimary.r == ui::ColorScheme::light().primary.r &&
           afterPrimary.r == ui::ColorScheme::dark().primary.r,
           "Nested Theme scopes must override and restore ColorScheme");

    theme.set(custom);
    window.update();
    expect(outerPrimary.r == 0x9A && outerPrimary.g == 0x7E && outerPrimary.b == 0x3B,
           "Updating MutableState<ColorScheme> must recompose with the new palette");

    window.setContent({});
    window.update();
}

void testSegmentedControl(ui::Window& window)
{
    const ui::MutableState selected{0};
    int rendered = -1;
    window.setContent([&](ui::Composer& root) {
        rendered = selected.get();
        ui::SegmentedControlStyle style;
        style.minSegmentWidth = 80;
        style.padding = 4;
        root.SegmentedControl("mode", {"Fit", "Cover", "Stretch"}, selected, style);
    });
    window.update();
    expect(rendered == 0, "SegmentedControl must start at initial MutableState index");

    // Focus via Tab and navigate with arrow/Home/End keys.
    key(window, SDLK_TAB);
    key(window, SDLK_RIGHT);
    expect(selected.get() == 1 && rendered == 1, "Right arrow must select the next segment");
    key(window, SDLK_END);
    expect(selected.get() == 2, "End key must select the last segment");
    key(window, SDLK_HOME);
    expect(selected.get() == 0, "Home key must select the first segment");

    // Pointer click on the third segment (centered 248px-wide control: 3 * 80 + 8).
    const auto winSize = window.size();
    click(window, winSize.width / 2.0f + 80.0f, winSize.height / 2.0f);
    expect(selected.get() == 2 && rendered == 2, "Clicking a segment must select it");

    // Bidirectional app -> UI sync.
    selected.set(1);
    window.update();
    expect(rendered == 1, "External MutableState write must update SegmentedControl");

    window.setContent({});
    window.update();
}

void testViewport(ui::Window& window)
{
    ui::WindowSize renderedSize{};
    int renderCalls = 0;
    const ui::MutableState canvasMode{0};
    constexpr ui::WindowSize fixedCanvas{1280, 720};
    window.setContent([&](ui::Composer& root) {
        ui::ViewportStyle vp;
        vp.sizeForWindow = [](ui::WindowSize drawable) {
            return ui::WindowSize{drawable.width - 20, drawable.height - 40};
        };
        const int mode = canvasMode.get();
        if (mode != 0) {
            vp.canvasSizeForWindow = [mode, fixedCanvas](ui::WindowSize drawable) {
                return mode == 1 ? fixedCanvas : drawable;
            };
        }
        root.Viewport("test-vp", [&](SDL_Renderer*, ui::WindowSize sz) -> SDL_Texture* {
            ++renderCalls;
            renderedSize = sz;
            return nullptr;
        }, vp);
    });
    window.update();
    const auto winSize = window.size();
    expect(renderCalls == 1 && renderedSize.width == winSize.width - 20 && renderedSize.height == winSize.height - 40,
           "Viewport must invoke render callback with its laid-out drawable pixel size");
    canvasMode.set(1);
    window.update();
    expect(renderedSize == fixedCanvas, "Fixed canvas mode must use the specified render resolution");
    const ui::WindowSize resized{winSize.width + 40, winSize.height + 30};
    window.resize(resized.width, resized.height);
    expect(SDL_SyncWindow(SDL_GetWindowFromID(window.id())), "Could not synchronize the viewport resize");
    window.update();
    expect(renderedSize == fixedCanvas, "Fixed canvas size must survive a window resize");
    canvasMode.set(2);
    window.update();
    expect(renderedSize == resized, "Window-following canvas must use the full drawable size");
    window.resize(winSize.width, winSize.height);
    expect(SDL_SyncWindow(SDL_GetWindowFromID(window.id())), "Could not restore the viewport test window");
    window.update();
    expect(renderedSize == winSize, "Window-following canvas must update its render resolution after resizing");
    window.setContent({});
    window.update();
}

void testDial(ui::Window& window)
{
    const ui::MutableState cutoff{0.5f};
    float rendered = -1.0f;
    window.setContent([&](ui::Composer& root) {
        rendered = cutoff.get();
        ui::DialStyle style;
        style.size = 64;
        style.dragSensitivity = 100.0f;
        style.bipolar = true;
        style.hasDefaultValue = true;
        style.defaultValue = 0.5f;
        root.Dial("cutoff", cutoff, 0.0f, 1.0f, style);
    });
    window.update();
    expect(std::abs(rendered - 0.5f) < 0.001f, "Dial must initialize from MutableState");

    // Vertical drag: dragging UP by 25px on 100px sensitivity adds +0.25 -> 0.75.
    const auto winSize = window.size();
    const float cx = winSize.width / 2.0f;
    const float cy = winSize.height / 2.0f;
    pointer(window, SDL_EVENT_MOUSE_BUTTON_DOWN, cx, cy);
    pointerMotion(window, cx, cy - 25.0f);
    pointer(window, SDL_EVENT_MOUSE_BUTTON_UP, cx, cy - 25.0f);
    expect(std::abs(cutoff.get() - 0.75f) < 0.01f && std::abs(rendered - 0.75f) < 0.01f,
           "Dragging a Dial upward must increase its MutableState value");

    pointer(window, SDL_EVENT_MOUSE_BUTTON_DOWN, cx, cy, SDL_BUTTON_MIDDLE);
    pointerMotion(window, cx - 25.0f, cy);
    pointer(window, SDL_EVENT_MOUSE_BUTTON_UP, cx - 25.0f, cy, SDL_BUTTON_MIDDLE);
    expect(std::abs(cutoff.get() - 0.5f) < 0.001f, "Middle-dragging a Dial left must decrease its value");

    // Double-click resets to defaultValue (0.5).
    SDL_Event dbl{};
    dbl.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    dbl.button.windowID = window.id();
    dbl.button.button = SDL_BUTTON_LEFT;
    dbl.button.clicks = 2;
    dbl.button.x = cx;
    dbl.button.y = cy;
    window.handleEvent(dbl);
    window.update();
    expect(std::abs(cutoff.get() - 0.5f) < 0.001f, "Double-clicking a Dial must reset it to defaultValue");

    // Mouse wheel increments value.
    SDL_Event wheel{};
    wheel.type = SDL_EVENT_MOUSE_WHEEL;
    wheel.wheel.windowID = window.id();
    wheel.wheel.y = 2.0f;
    window.handleEvent(wheel);
    window.update();
    expect(cutoff.get() > 0.54f, "Scrolling the mouse wheel over a Dial must increment its value");

    // Keyboard End / Home / Backspace reset.
    key(window, SDLK_END);
    expect(std::abs(cutoff.get() - 1.0f) < 0.001f, "End key must set Dial to maxValue");
    key(window, SDLK_BACKSPACE);
    expect(std::abs(cutoff.get() - 0.5f) < 0.001f, "Backspace must reset Dial to defaultValue");

    click(window, cx, cy);
    expect(window.wantsTextInput(), "Clicking a Dial must start text editing");
    textInput(window, "0.65");
    expect(std::abs(cutoff.get() - 0.5f) < 0.001f, "A draft must not change the dial before commit");
    key(window, SDLK_RETURN);
    expect(std::abs(cutoff.get() - 0.65f) < 0.001f && !window.wantsTextInput(),
           "Enter must commit a valid dial value and close the editor");

    click(window, cx, cy);
    textInput(window, "0.7bad");
    key(window, SDLK_RETURN);
    expect(std::abs(cutoff.get() - 0.65f) < 0.001f, "Invalid dial input must preserve the committed value");

    click(window, cx, cy);
    textInput(window, "1e400");
    key(window, SDLK_RETURN);
    expect(cutoff.get() == 1.0f, "Numeric input above the range must snap to the maximum");

    key(window, SDLK_RETURN);
    textInput(window, "-2.5");
    click(window, 0.0f, 0.0f);
    expect(cutoff.get() == 0.0f, "Leaving the editor must commit and clamp to the minimum");

    click(window, cx, cy);
    textInput(window, "0.25");
    key(window, SDLK_ESCAPE);
    expect(cutoff.get() == 0.0f && !window.wantsTextInput(), "Escape must discard a dial draft");

    window.setContent({});
    window.update();
}

void testIntegerField(ui::Window& window)
{
    const ui::MutableState draft{std::string("40")};
    window.setContent([&](ui::Composer& root) {
        root.IntegerField("dimension", draft, 1, 100);
    });
    window.update();
    const auto size = window.size();
    const float x = size.width * 0.5f;
    const float y = size.height * 0.5f;

    if (auto* cursor = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NS_RESIZE)) {
        SDL_DestroyCursor(cursor);
        pointerMotion(window, x, y);
        expect(SDL_GetCursor() != SDL_GetDefaultCursor(), "Hovering on an integer must show the scrub cursor");
        pointerMotion(window, 0.0f, 0.0f);
        expect(SDL_GetCursor() == SDL_GetDefaultCursor(), "Leaving an integer must restore the default cursor");
    }

    pointer(window, SDL_EVENT_MOUSE_BUTTON_DOWN, x, y, SDL_BUTTON_MIDDLE);
    expect(!window.wantsTextInput(), "Middle-dragging an integer must not start text editing");
    pointerMotion(window, x, y - 20.0f);
    expect(draft.get() == "60", "An upward middle drag must increase the integer");
    pointer(window, SDL_EVENT_MOUSE_BUTTON_UP, x, y - 20.0f);
    pointerMotion(window, x, y - 80.0f);
    expect(draft.get() == "100", "Scrubbing must clamp at the upper bound and ignore other button releases");
    pointer(window, SDL_EVENT_MOUSE_BUTTON_UP, x, y - 80.0f, SDL_BUTTON_MIDDLE);
    pointerMotion(window, x, y + 20.0f);
    expect(draft.get() == "100", "Middle-button release must end scrubbing");

    pointer(window, SDL_EVENT_MOUSE_BUTTON_DOWN, x, y);
    pointerMotion(window, x - 15.0f, y);
    expect(draft.get() == "85" && !window.wantsTextInput(), "Left-dragging must scrub without opening the editor");
    pointer(window, SDL_EVENT_MOUSE_BUTTON_UP, x - 15.0f, y);
    expect(!window.wantsTextInput(), "Releasing a scrub must not open the editor");

    pointer(window, SDL_EVENT_MOUSE_BUTTON_DOWN, x, y);
    pointerMotion(window, x + 1.0f, y);
    expect(draft.get() == "85", "A tiny pointer movement must be treated as a click");
    pointer(window, SDL_EVENT_MOUSE_BUTTON_UP, x + 1.0f, y);
    textInput(window, "52");
    expect(draft.get() == "52", "Clicking an integer must allow typing a replacement");
    textInput(window, "px");
    expect(draft.get() == "52", "Integer fields must reject nonnumeric input");

    SDL_SetModState(SDL_KMOD_SHIFT);
    pointer(window, SDL_EVENT_MOUSE_BUTTON_DOWN, x, y, SDL_BUTTON_MIDDLE);
    pointerMotion(window, x, y + 10.0f);
    pointer(window, SDL_EVENT_MOUSE_BUTTON_UP, x, y + 10.0f, SDL_BUTTON_MIDDLE);
    SDL_SetModState(SDL_KMOD_NONE);
    expect(draft.get() == "50", "Shift must reduce integer scrub sensitivity");

    pointer(window, SDL_EVENT_MOUSE_BUTTON_DOWN, x, y, SDL_BUTTON_MIDDLE);
    pointerMotion(window, x + 15.0f, y, false);
    pointerMotion(window, x, y, false);
    pointer(window, SDL_EVENT_MOUSE_BUTTON_UP, x, y, SDL_BUTTON_MIDDLE);
    expect(draft.get() == "50", "A drag back to the starting point must work between redraws");

    window.setContent({});
    window.update();
}

void testTextArea(ui::Window& window)
{
    const ui::MutableState log{std::string("Line 1\nLine 2")};
    window.setContent([&](ui::Composer& root) {
        ui::TextAreaStyle style;
        style.width = 240;
        style.height = 60;
        root.TextArea("log", log, style);
    });
    window.update();

    key(window, SDLK_TAB);
    expect(window.wantsTextInput(), "Focusing an editable TextArea must enable text input");
    key(window, SDLK_RETURN);
    textInput(window, "Line 3");
    expect(log.get() == "Line 1\nLine 2\nLine 3", "Editable TextArea must support newlines and text input");
    key(window, SDLK_BACKSPACE);
    expect(log.get() == "Line 1\nLine 2\nLine ", "Backspace must remove the last character in TextArea");

    // Read-only TextArea must not claim text input focus.
    window.setContent([&](ui::Composer& root) {
        ui::TextAreaStyle ro;
        ro.width = 240;
        ro.height = 60;
        root.TextArea("ro-log", "Debug frame 1\nFPS: 60.0", ro);
    });
    window.update();
    key(window, SDLK_TAB);
    expect(!window.wantsTextInput(), "Read-only TextArea must not activate text input");

    window.setContent({});
    window.update();
}

#ifdef _WIN32
void testWin32Embedding()
{
    using ParentWindow = std::unique_ptr<std::remove_pointer_t<HWND>, decltype(&DestroyWindow)>;
    const auto createParent = [] {
        return ParentWindow(CreateWindowExW(0, L"STATIC", L"Host", WS_OVERLAPPEDWINDOW,
                                             0, 0, 640, 480, nullptr, nullptr, nullptr, nullptr), DestroyWindow);
    };
    const auto parent = createParent();
    const auto otherParent = createParent();
    expect(parent && otherParent, "Could not create native host windows");

    ui::WindowOptions options;
    options.fontAsset = ui::assets::TestAssets().find("assets/fonts/SpaceMono-Regular.ttf");
    options.width = 400;
    options.height = 240;

    const ui::MutableState count{0};
    const ui::MutableState otherCount{0};
    const auto setCounter = [](ui::Window& window, const ui::MutableState<int>& value) {
        window.setContent([value](ui::Composer& root) {
            root.Button("increment", "Increment", [value] { value.set(value.get() + 1); });
        });
        window.update();
    };
    const auto nativeClick = [](HWND child) {
        constexpr LPARAM center = MAKELPARAM(200, 120);
        SendMessageW(child, WM_MOUSEMOVE, 0, center);
        SendMessageW(child, WM_LBUTTONDOWN, MK_LBUTTON, center);
        SendMessageW(child, WM_LBUTTONUP, 0, center);
    };

    ui::Window other(options, otherParent.get());
    setCounter(other, otherCount);
    const HWND otherChild = GetWindow(otherParent.get(), GW_CHILD);
    expect(otherChild, "The second editor must have a native child window");

    HWND child = nullptr;
    {
        ui::Window window(options, parent.get());
        setCounter(window, count);
        child = GetWindow(parent.get(), GW_CHILD);
        expect(child && GetParent(child) == parent.get(), "The editor must own a child of the host HWND");
        expect(std::string_view(SDL_GetRendererName(window.renderer())) == "direct3d11",
               "Embedded Windows editors must use D3D11 by default");

        constexpr UINT hostMessage = WM_APP + 1;
        expect(PostMessageW(parent.get(), hostMessage, 0, 0), "Could not queue a host message");
        nativeClick(child);
        nativeClick(otherChild);
        window.update();
        MSG message{};
        expect(PeekMessageW(&message, parent.get(), hostMessage, hostMessage, PM_REMOVE),
               "Updating the editor must leave Win32 message dispatch to the host");
        expect(count.get() == 1 && otherCount.get() == 0, "Editor input must stay with its target HWND");
        other.update();
        expect(otherCount.get() == 1, "Updating one editor must preserve another editor's queued input");

        window.resize(500, 300);
        window.update();
        expect(window.size() == ui::WindowSize{500, 300}, "The embedded drawable must follow the editor size");
        RECT bounds{};
        expect(GetClientRect(child, &bounds) && bounds.right == 500 && bounds.bottom == 300,
               "Resizing the editor must resize its child HWND");

        const ui::MutableState text{std::string{}};
        window.setContent([text](ui::Composer& root) { root.TextField("value", text); });
        window.update();
        SendMessageW(child, WM_MOUSEMOVE, 0, MAKELPARAM(250, 150));
        SendMessageW(child, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(250, 150));
        SendMessageW(child, WM_LBUTTONUP, 0, MAKELPARAM(250, 150));
        window.update();
        expect(window.wantsTextInput(), "A native click must focus the embedded text field");
        SendMessageW(child, WM_CHAR, L'x', 1);
        window.update();
        expect(text.get() == "x", "Native text input must reach the focused editor field");
    }
    expect(!IsWindow(child) && IsWindow(parent.get()), "Detaching must destroy only the editor child");
    expect(IsWindow(otherChild), "Detaching one editor must preserve the other editor");

    auto badOptions = options;
    badOptions.rendererDriver = "missing-layerlive-test-renderer";
    bool failed = false;
    try {
        ui::Window window(badOptions, parent.get());
    } catch (const std::runtime_error&) {
        failed = true;
    }
    expect(failed && !GetWindow(parent.get(), GW_CHILD), "A failed attach must clean up the editor child");
    ui::Window reopened(options, parent.get());
    setCounter(reopened, count);
    nativeClick(GetWindow(parent.get(), GW_CHILD));
    reopened.update();
    expect(count.get() == 2, "The host must be able to reopen an editor");

    const ui::MutableState mix{0.5f};
    reopened.setContent([mix](ui::Composer& root) { root.Dial("mix", mix, 0.0f, 1.0f); });
    reopened.update();
    child = GetWindow(parent.get(), GW_CHILD);
    SendMessageW(child, WM_MOUSEMOVE, 0, MAKELPARAM(200, 120));
    SendMessageW(child, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(200, 120));
    SendMessageW(child, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(200, 90));
    SendMessageW(child, WM_LBUTTONUP, 0, MAKELPARAM(200, 90));
    reopened.update();
    const float dragged = mix.get();
    expect(dragged > 0.5f, "Dragging an embedded dial must increase its value");
    SendMessageW(child, WM_KEYDOWN, VK_DOWN, 1);
    reopened.update();
    expect(mix.get() < dragged, "Native navigation keys must reach the focused dial");
}
#endif

} // namespace

int main(int argc, char** argv)
{
    try {
#ifdef _WIN32
        if (argc == 2 && std::string_view(argv[1]) == "--win32") {
            testWin32Embedding();
            return 0;
        }
#endif
        expect(argc == 3, "Expected a path to a test font and an SDL renderer name");
        ui::WindowOptions options;
        if (std::string_view(argv[1]) == "--embedded") {
            const auto bundle = ui::assets::TestAssets();
            testEmbeddedBytes(bundle);
            options.fontAsset = bundle.find("assets/fonts/SpaceMono-Regular.ttf");
            expect(static_cast<bool>(options.fontAsset), "Missing embedded test font");
        } else {
            options.fontPath = argv[1];
        }
        options.width = 400;
        options.height = 240;
        ui::Window window(options);
        auto* renderer = SDL_GetRenderer(SDL_GetWindowFromID(window.id()));
        expect(renderer && std::string(SDL_GetRendererName(renderer)) == argv[2],
               "SDL selected a different renderer than requested");
        const auto assets = ui::assets::TestAssets();
        testContentScale();
        testBitmapSampling(renderer, assets);
        testCounter(window);
        testNestedCentering(window);
        testLinearLayout(window);
        testFocusAndDependencies(window);
        testSvgIcons(window, assets.find("assets/icons/plus.svg"));
        testResponsiveImage(window, assets.find("assets/images/sampling-grid.png"));
        testImageLayoutOnResize(window, assets.find("assets/images/sampling-grid.png"));
        testTextFieldAndSlider(window);
        testColorScheme(window);
        testSegmentedControl(window);
        testViewport(window);
        testDial(window);
        testIntegerField(window);
        testTextArea(window);
        testAppEventLoop(window);
        return 0;
    } catch (const std::exception& error) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "%s", error.what());
        return 1;
    }
}
