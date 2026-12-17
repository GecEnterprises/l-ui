#pragma once

#include <layerlive/assets.hpp>

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_pixels.h>
#include <SDL3/SDL_render.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace layerlive::ui {

namespace detail {
struct Revision {
    std::uint64_t version = 0;
};
void observe(const std::shared_ptr<const Revision>& revision);
struct Node;
struct CompositionAccess;
}

// Main-thread state. Copies share the same value, so handlers can capture it by value.
template<class T>
class MutableState {
public:
    explicit MutableState(T value) : cell_(std::make_shared<Cell>(std::move(value))) {}

    const T& get() const
    {
        detail::observe(cell_);
        return cell_->value;
    }

    void set(T value) const
    {
        if (cell_->value == value) return;
        cell_->value = std::move(value);
        ++cell_->version;
    }

    template<class F>
    void update(F&& transform) const
    {
        set(std::invoke(std::forward<F>(transform), std::as_const(cell_->value)));
    }

private:
    struct Cell : detail::Revision {
        explicit Cell(T initial) : value(std::move(initial)) {}
        T value;
    };
    std::shared_ptr<Cell> cell_;
};

template<class T>
MutableState(T) -> MutableState<T>;

enum class Alignment { Start, Center, End };
enum class Orientation { Horizontal, Vertical };

constexpr SDL_Color hexColor(std::uint32_t rgb, Uint8 alpha = 255) noexcept
{
    return {
        static_cast<Uint8>((rgb >> 16) & 0xFF),
        static_cast<Uint8>((rgb >> 8) & 0xFF),
        static_cast<Uint8>(rgb & 0xFF),
        alpha,
    };
}

struct ColorScheme {
    SDL_Color background{22, 28, 37, 255};
    SDL_Color onBackground{239, 242, 248, 255};
    SDL_Color surface{32, 41, 53, 255};
    SDL_Color onSurface{239, 242, 248, 255};
    SDL_Color surfaceVariant{47, 58, 73, 255};
    SDL_Color onSurfaceVariant{166, 180, 196, 255};
    SDL_Color primary{133, 217, 199, 255};
    SDL_Color onPrimary{15, 26, 34, 255};
    SDL_Color secondary{166, 233, 218, 255};
    SDL_Color onSecondary{15, 26, 34, 255};
    SDL_Color outline{68, 83, 104, 255};
    SDL_Color focus{238, 248, 246, 255};
    // When true, widgets default to borderless tonal surfaces instead of resting outlines.
    bool outlineless = false;

    static constexpr ColorScheme dark() noexcept { return {}; }

    static constexpr ColorScheme light() noexcept
    {
        return {
            hexColor(0xF5F7FA),
            hexColor(0x18202A),
            hexColor(0xFFFFFF),
            hexColor(0x18202A),
            hexColor(0xE3E8EF),
            hexColor(0x526072),
            hexColor(0x2A7B6F),
            hexColor(0xFFFFFF),
            hexColor(0x3F9B8D),
            hexColor(0xFFFFFF),
            hexColor(0xB8C4D4),
            hexColor(0x2A7B6F),
            false,
        };
    }

    bool operator==(const ColorScheme& other) const noexcept
    {
        const auto eq = [](SDL_Color a, SDL_Color b) {
            return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
        };
        return eq(background, other.background) &&
               eq(onBackground, other.onBackground) &&
               eq(surface, other.surface) &&
               eq(onSurface, other.onSurface) &&
               eq(surfaceVariant, other.surfaceVariant) &&
               eq(onSurfaceVariant, other.onSurfaceVariant) &&
               eq(primary, other.primary) &&
               eq(onPrimary, other.onPrimary) &&
               eq(secondary, other.secondary) &&
               eq(onSecondary, other.onSecondary) &&
               eq(outline, other.outline) &&
               eq(focus, other.focus) &&
               outlineless == other.outlineless;
    }

    bool operator!=(const ColorScheme& other) const noexcept { return !(*this == other); }
};

struct LayoutSurface {
    int minWidth = 0;
    int minHeight = 0; // Columns distribute extra height after each row.
    int cornerRadius = 0;
    SDL_Color background{0, 0, 0, 0};
    AssetView backgroundTexture{}; // Optional bitmap filling the surface bounds.
    std::function<void(SDL_FRect)> onBounds;
};

struct LinearLayoutStyle {
    int spacing = 12;
    int padding = 0;
    Alignment crossAxisAlignment = Alignment::Center;
    LayoutSurface surface{};
};

struct ColumnStyle {
    int spacing = 12;
    int padding = 0;
    Alignment horizontalAlignment = Alignment::Center;
    LayoutSurface surface{};
};

struct TextStyle {
    int size = 20;
    SDL_Color color{239, 242, 248, 255};
    int letterSpacing = -1; // Pixels added to each glyph advance.
    bool monospaced = false;
    AssetView fontAsset{}; // Optional override. The bytes must outlive the window.
    SDL_Color shadow{0, 0, 0, 0}; // Optional drop shadow color when alpha > 0.
    SDL_FPoint shadowOffset{0.0f, 1.0f}; // Drop shadow offset in pixels.
    float shadowBlur = 0.0f; // Soft shadow blur radius in pixels (0 = crisp).
    SDL_Color gradientBottom{0, 0, 0, 0}; // Optional vertical gradient bottom color (top = color) when alpha > 0.
    SDL_Color strokeColor{0, 0, 0, 0}; // Optional outer stroke color when strokeWidth > 0 and alpha > 0.
    float strokeWidth = 0.0f; // Outer stroke thickness in pixels.
    SDL_Color bevelHighlight{0, 0, 0, 0}; // Optional top-edge inner emboss highlight when alpha > 0.
    SDL_Color bevelShadow{0, 0, 0, 0}; // Optional bottom-edge inner bevel shadow when alpha > 0.
    SDL_Color glowColor{0, 0, 0, 0}; // Optional soft outer glow color when glowRadius > 0 and alpha > 0.
    float glowRadius = 0.0f; // Outer glow blur radius in pixels.
    bool metallic = false; // Multi-band chrome/brushed-metal reflection shader with diagonal specular sheen.
};

struct SvgIcon {
    AssetView asset;
    int size = 18;
    SDL_Color tint{255, 255, 255, 255};
};

enum class ContentScale {
    Fit, Crop, Cover = Crop, FillBounds, Stretch = FillBounds,
    Inside, FillWidth, FillHeight, None
};

enum class ImageSampling { Nearest, Linear, Antialias };

struct WindowSize {
    int width = 0;
    int height = 0;
    bool operator==(const WindowSize& other) const noexcept
    {
        return width == other.width && height == other.height;
    }
};

struct ImageStyle {
    // Zero uses the image's natural size or derives that axis from the other dimension.
    int width = 0;
    int height = 0;
    ContentScale contentScale = ContentScale::Fit;
    ImageSampling sampling = ImageSampling::Antialias;
    Alignment horizontalAlignment = Alignment::Center;
    Alignment verticalAlignment = Alignment::Center;
    SDL_Color background{0, 0, 0, 0};
    // Optional layout callback. Returns nonnegative dimensions in drawable pixels
    // for the current window size, overriding width and height.
    std::function<WindowSize(WindowSize)> sizeForWindow;
};

struct ViewportStyle {
    int width = 0;
    int height = 0;
    SDL_Color background{0, 0, 0, 0};
    SDL_Color border{0, 0, 0, 0};
    // Optional layout callback returning dimensions in drawable pixels for the current window size.
    std::function<WindowSize(WindowSize)> sizeForWindow;
    // Optional canvas dimensions for the current window size. By default the canvas matches the viewport.
    std::function<WindowSize(WindowSize)> canvasSizeForWindow;
    ContentScale contentScale = ContentScale::Stretch;
    std::function<void(float, float)> onScroll;
    // Normalized [0, 1] local pointer coordinates (u, v) on press (0), drag (1), release (2).
    std::function<void(float u, float v, int phase)> onPointer;
    bool horizontalCursor = false; // Show horizontal resize cursor on hover when true.
    std::string scrollHint;
    TextStyle scrollHintStyle{};
    SDL_FPoint scrollPosition{}; // Normalized horizontal and vertical values.
};

using ViewportRender = std::function<SDL_Texture*(SDL_Renderer*, WindowSize)>;

struct ButtonStyle {
    TextStyle label{18, {15, 26, 34, 255}};
    int horizontalPadding = 24;
    int verticalPadding = 12;
    int minWidth = 148;
    SDL_Color background{133, 217, 199, 255};
    SDL_Color hovered{166, 233, 218, 255};
    SDL_Color pressed{101, 184, 168, 255};
    SDL_Color border{0, 0, 0, 0}; // Nonzero alpha draws an outline border.
    int borderWidth = 1;
    SDL_Color focus{238, 248, 246, 255};
    SvgIcon leadingIcon;
    int iconSpacing = 8;
    // Drop on the nearest member of this group. Defaults to the handle bounds.
    std::string reorderGroup;
    std::function<void(const std::string& targetId)> onReorder;
    std::function<SDL_FRect()> reorderBounds;
    int minHeight = 0; // Optional minimum button height in drawable pixels.
    std::function<void()> onHover; // Invoked once when the pointer enters the button.
};

struct SegmentedControlStyle {
    TextStyle label{15, {239, 242, 248, 255}};
    int horizontalPadding = 16;
    int verticalPadding = 7;
    int minSegmentWidth = 76;
    int padding = 3;
    SDL_Color container{32, 41, 53, 255};
    SDL_Color border{68, 83, 104, 255};
    SDL_Color divider{68, 83, 104, 150};
    SDL_Color selectedBackground{133, 217, 199, 255};
    SDL_Color selectedText{15, 26, 34, 255};
    SDL_Color hoveredBackground{47, 58, 73, 160};
    SDL_Color focus{238, 248, 246, 255};
};

struct TextFieldStyle {
    TextStyle text{16, {239, 242, 248, 255}};
    TextStyle placeholder{16, {132, 146, 166, 255}};
    int width = 240;
    int horizontalPadding = 12;
    int verticalPadding = 8;
    SDL_Color background{34, 43, 56, 255};
    SDL_Color hovered{41, 52, 68, 255};
    SDL_Color border{68, 83, 104, 255};
    SDL_Color focus{133, 217, 199, 255};
    SDL_Color cursor{239, 242, 248, 255};
    SDL_Color selection{74, 128, 124, 180};
    std::string placeholderText;
    int height = 0; // Zero fits the text and padding.
    std::function<void()> onSubmit;
};

struct DialogStyle {
    int width = 320;
    int padding = 16;
    int spacing = 10;
    int borderWidth = 1;
    SDL_Color backdrop{0, 0, 0, 175};
    SDL_Color background{32, 41, 53, 255};
    SDL_Color border{68, 83, 104, 255};
    Alignment horizontalAlignment = Alignment::Center;
    Alignment verticalAlignment = Alignment::Center;
};

struct TextAreaStyle {
    TextStyle text{13, {239, 242, 248, 255}};
    TextStyle placeholder{13, {132, 146, 166, 255}};
    int width = 320;
    int height = 100;
    int horizontalPadding = 10;
    int verticalPadding = 8;
    bool readOnly = false;
    SDL_Color background{34, 43, 56, 255};
    SDL_Color border{68, 83, 104, 255};
    SDL_Color focus{133, 217, 199, 255};
    SDL_Color scrollbarTrack{47, 58, 73, 120};
    SDL_Color scrollbarThumb{133, 217, 199, 180};
    std::string placeholderText;
    // Optional layout callback returning dimensions in drawable pixels for the current window size.
    std::function<WindowSize(WindowSize)> sizeForWindow;
};

struct SliderStyle {
    int width = 240;
    int height = 28;
    int trackHeight = 6;
    int thumbRadius = 9;
    float step = 0.0f; // Zero for continuous values.
    SDL_Color track{55, 68, 86, 255};
    SDL_Color activeTrack{133, 217, 199, 255};
    SDL_Color thumb{239, 242, 248, 255};
    SDL_Color thumbHovered{255, 255, 255, 255};
    SDL_Color thumbPressed{166, 233, 218, 255};
    SDL_Color focus{238, 248, 246, 255};
};

struct DialStyle {
    int size = 24;                  // Outer ring diameter in drawable pixels.
    int cellWidth = 120;            // Width of a labeled dial (0 = auto).
    int arcThickness = 2;           // Thickness of the 270-degree outer ring.
    float step = 0.0f;              // Zero for continuous values.
    float dragSensitivity = 160.0f; // Pixels of vertical drag for full range.
    float fineMultiplier = 0.2f;    // Sensitivity multiplier while holding Shift.
    bool bipolar = false;           // Fill active arc from 12 o'clock center instead of min.
    bool hasDefaultValue = false;   // Double-click or Backspace resets to defaultValue when true.
    float defaultValue = 0.0f;
    std::string label;
    std::string valueText;
    TextStyle labelStyle{11, {239, 242, 248, 255}};
    TextStyle valueStyle{13, {166, 180, 196, 255}, 0, true};
    SDL_Color cardBackground{32, 41, 53, 255};
    SDL_Color headerBackground{47, 58, 73, 255};
    SDL_Color border{68, 83, 104, 255};
    SDL_Color track{55, 68, 86, 255};
    SDL_Color activeTrack{133, 217, 199, 255};
    SDL_Color knob{22, 28, 37, 255};
    SDL_Color indicator{166, 233, 218, 255};
    SDL_Color indicatorHovered{255, 255, 255, 255};
    SDL_Color focus{238, 248, 246, 255};
    int cellHeight = 36;            // Minimum height of a labeled dial.
    int enumCount = 0;              // Two or more evenly spaced stops override step and show dots.
    float spacingScale = 1.0f;      // Scales dial insets and label gaps for high/low DPI.
    // Optional square bitmap with a 12 o'clock pointer. Replaces knob and needle.
    // Keep the asset bytes alive for the lifetime of the window.
    AssetView knobTexture{};
    Uint8 knobOpacity = 255;
    bool groundedShadow = false; // Static two-layer contact + ambient drop shadow beneath the knob.
    int tickCount = 0;           // Optional crisp radial tick marks around the 270-degree sweep.
    SDL_Color tickColor{0, 0, 0, 0};
    float tickLength = 0.0f;     // Tick length in pixels (0 = auto from arcThickness/size).
    bool clickToggle = false;    // Hybrid power-knob: clicking the knob toggles Off (minValue) / On (last active).
    float clickToggleRestore = 36.0f; // Value restored on first click when toggled On from minValue.
};

class Composer;
using Content = std::function<void(Composer&)>;

class Composer {
public:
    Composer(const Composer&) = delete;
    Composer& operator=(const Composer&) = delete;

    void Column(ColumnStyle style, const Content& children);
    void Row(LinearLayoutStyle style, const Content& children);
    void LinearLayout(Orientation orientation, LinearLayoutStyle style, const Content& children);
    // Scopes a ColorScheme for all widgets composed inside children (Jetpack Compose MaterialTheme style).
    void Theme(const ColorScheme& scheme, const Content& children);
    const ColorScheme& colors() const noexcept { return scheme_; }
    void Text(std::string text, TextStyle style = {});
    void Icon(SvgIcon icon);
    void Image(AssetView bitmap, ImageStyle style = {});
    void Image(std::string path, ImageStyle style = {});
    void Viewport(std::string id, ViewportRender render, ViewportStyle style = {});
    // IDs are unique within a window and preserve focus across recompositions.
    void Button(std::string id, std::string label, std::function<void()> onClick,
                ButtonStyle style = {});
    void TextField(std::string id, std::string value,
                   std::function<void(std::string)> onValueChange,
                   TextFieldStyle style = {});
    void TextField(std::string id, const MutableState<std::string>& state,
                   TextFieldStyle style = {});
    // Editable integer draft. Dragging clamps to the range; typed drafts may be empty or out of range.
    void IntegerField(std::string id, const MutableState<std::string>& state, int minValue, int maxValue,
                      TextFieldStyle style = {});
    void TextArea(std::string id, std::string value, TextAreaStyle style = {});
    void TextArea(std::string id, std::string value,
                  std::function<void(std::string)> onValueChange, TextAreaStyle style = {});
    void TextArea(std::string id, const MutableState<std::string>& state, TextAreaStyle style = {});
    void Slider(std::string id, float value, float minValue, float maxValue,
                std::function<void(float)> onValueChange,
                SliderStyle style = {});
    void Slider(std::string id, const MutableState<float>& state,
                float minValue = 0.0f, float maxValue = 1.0f,
                SliderStyle style = {});
    void Dial(std::string id, float value, float minValue, float maxValue,
              std::function<void(float)> onValueChange, DialStyle style = {});
    void Dial(std::string id, const MutableState<float>& state,
              float minValue = 0.0f, float maxValue = 1.0f, DialStyle style = {});
    void SegmentedControl(std::string id, std::vector<std::string> options, int selectedIndex,
                          std::function<void(int)> onSelect, SegmentedControlStyle style = {});
    void SegmentedControl(std::string id, std::vector<std::string> options,
                          const MutableState<int>& selectedIndex, SegmentedControlStyle style = {});
    // Modal overlay dialog centered over the window. Captures input and dims the background.
    // onDismiss (optional) is invoked on Escape or clicking outside the dialog card.
    void Dialog(std::string id, const Content& children, DialogStyle style = {},
                std::function<void()> onDismiss = {});

private:
    friend struct detail::CompositionAccess;
    explicit Composer(std::vector<detail::Node>& nodes, ColorScheme scheme = ColorScheme::dark())
        : nodes_(nodes), scheme_(scheme) {}
    std::vector<detail::Node>& nodes_;
    ColorScheme scheme_;
};

struct WindowOptions {
    std::string title = "Layerlive";
    std::string fontPath;
    int width = 800;
    int height = 450;
    int minWidth = 0;
    int minHeight = 0;
    SDL_Color background{22, 28, 37, 255};
    Alignment horizontalAlignment = Alignment::Center;
    Alignment verticalAlignment = Alignment::Center;
    // When set, this memory takes precedence over fontPath and must outlive the window.
    AssetView fontAsset;
    ColorScheme colorScheme = ColorScheme::dark();
    // Optional SDL renderer driver name (e.g. "vulkan"). Empty uses SDL's default.
    std::string rendererDriver;
    // SDL VSync mode (0 = disabled, 1 = vsync, -1 = adaptive).
    int vsync = 0;
    // Optional typeface for numeric readouts and other monospaced text.
    AssetView monoFontAsset;
};

class Window {
public:
    explicit Window(const WindowOptions& options);
#ifdef _WIN32
    // Creates an editor child of a host-owned Win32 HWND. Use on the host UI
    // thread, call update() from its UI loop, and destroy before the parent.
    Window(const WindowOptions& options, void* parentHwnd);
#endif
    ~Window();
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;

    void setContent(Content content);
    SDL_WindowID id() const;
    SDL_Renderer* renderer() const;
    // Reading drawable pixels during composition makes the content respond to resizing.
    WindowSize size() const;
    // Requests a client size in SDL window coordinates.
    void resize(int width, int height);
    void requestRedraw();
    bool isOpen() const;
    // True while a TextField has keyboard focus so app shortcuts can yield to typing.
    bool wantsTextInput() const;
    void close();

    // Use these two methods when the application owns its SDL event loop.
    void handleEvent(const SDL_Event& event);
    // Embedded Windows editors also consume their queued input here.
    void update();

    // Convenience loop for a standalone window. When onFrame is provided, runs continuously
    // (polling events without blocking) for real-time animated viewports.
    void run(const std::function<void(const SDL_Event&)>& onEvent = {},
             const std::function<void()>& onFrame = {});

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace layerlive::ui
