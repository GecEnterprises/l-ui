#include <layerlive/ui.hpp>

#include "bitmap.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <SDL3_image/SDL_image.h>
#include <SDL3_ttf/SDL_ttf.h>

#ifdef _WIN32
#include <SDL3/SDL_main.h>
#include <windows.h>
#include <commctrl.h>
#endif

#include <algorithm>
#include <charconv>
#include <cmath>
#include <deque>
#include <exception>
#include <limits>
#include <locale>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <variant>

namespace layerlive::ui {
namespace detail {

struct Dependency {
    std::shared_ptr<const Revision> revision;
    std::uint64_t version;
};

thread_local std::vector<Dependency>* activeReads = nullptr;

class ReadScope {
public:
    explicit ReadScope(std::vector<Dependency>& reads) : previous_(std::exchange(activeReads, &reads)) {}
    ~ReadScope() { activeReads = previous_; }

private:
    std::vector<Dependency>* previous_;
};

void observe(const std::shared_ptr<const Revision>& revision)
{
    if (!activeReads) return;
    const auto alreadyRead = std::any_of(activeReads->begin(), activeReads->end(),
        [&](const Dependency& dependency) { return dependency.revision == revision; });
    if (!alreadyRead) activeReads->push_back({revision, revision->version});
}

struct PreparedText {
    Resource<TTF_Text, TTF_DestroyText> text;
    Resource<SDL_Texture, SDL_DestroyTexture> shadedTexture;
    SDL_FPoint shadedOffset{};
    SDL_FPoint shadedSize{};
    SDL_FPoint size{};
};

bool hasAdvancedTextShading(const TextStyle& s) noexcept
{
    return (s.shadow.a != 0 && s.shadowBlur > 0.0f)
        || s.gradientBottom.a != 0
        || (s.strokeColor.a != 0 && s.strokeWidth > 0.0f)
        || s.bevelHighlight.a != 0
        || s.bevelShadow.a != 0
        || (s.glowColor.a != 0 && s.glowRadius > 0.0f)
        || s.metallic;
}

std::uint64_t textStyleShadingHash(const TextStyle& s) noexcept
{
    if (!hasAdvancedTextShading(s)) return 0;
    std::uint64_t h = 14695981039346656037ULL;
    auto mix = [&](std::uint64_t v) {
        h ^= v;
        h *= 1099511628211ULL;
    };
    auto mixColor = [&](SDL_Color c) {
        mix((static_cast<std::uint64_t>(c.r) << 24) | (static_cast<std::uint64_t>(c.g) << 16)
            | (static_cast<std::uint64_t>(c.b) << 8) | static_cast<std::uint64_t>(c.a));
    };
    auto mixFloat = [&](float f) {
        mix(static_cast<std::uint64_t>(static_cast<std::int64_t>(std::lround(f * 100.0f))));
    };
    mixColor(s.shadow);
    mixFloat(s.shadowOffset.x);
    mixFloat(s.shadowOffset.y);
    mixFloat(s.shadowBlur);
    mixColor(s.gradientBottom);
    mixColor(s.strokeColor);
    mixFloat(s.strokeWidth);
    mixColor(s.bevelHighlight);
    mixColor(s.bevelShadow);
    mixColor(s.glowColor);
    mixFloat(s.glowRadius);
    mix(s.metallic ? 1ULL : 0ULL);
    return h == 0 ? 1 : h;
}

std::vector<float> blurAlphaField(const std::vector<float>& src, int w, int h, float radius)
{
    if (radius <= 0.15f) return src;
    const int r = std::max(1, static_cast<int>(std::ceil(radius * 2.0f)));
    const float sigma = std::max(0.4f, radius * 0.75f);
    const float inv2Sigma2 = 1.0f / (2.0f * sigma * sigma);
    std::vector<float> kernel(static_cast<std::size_t>(2 * r + 1));
    float sum = 0.0f;
    for (int i = -r; i <= r; ++i) {
        const float wgt = std::exp(-(i * i) * inv2Sigma2);
        kernel[static_cast<std::size_t>(i + r)] = wgt;
        sum += wgt;
    }
    for (float& wgt : kernel) wgt /= sum;

    std::vector<float> tmp(static_cast<std::size_t>(w * h), 0.0f);
    for (int y = 0; y < h; ++y) {
        const int row = y * w;
        for (int x = 0; x < w; ++x) {
            float acc = 0.0f;
            for (int k = -r; k <= r; ++k) {
                const int sx = std::clamp(x + k, 0, w - 1);
                acc += src[static_cast<std::size_t>(row + sx)] * kernel[static_cast<std::size_t>(k + r)];
            }
            tmp[static_cast<std::size_t>(row + x)] = acc;
        }
    }
    std::vector<float> dst(static_cast<std::size_t>(w * h), 0.0f);
    for (int y = 0; y < h; ++y) {
        const int row = y * w;
        for (int x = 0; x < w; ++x) {
            float acc = 0.0f;
            for (int k = -r; k <= r; ++k) {
                const int sy = std::clamp(y + k, 0, h - 1);
                acc += tmp[static_cast<std::size_t>(sy * w + x)] * kernel[static_cast<std::size_t>(k + r)];
            }
            dst[static_cast<std::size_t>(row + x)] = acc;
        }
    }
    return dst;
}

void compositeOver(std::vector<Uint8>& rgba, int w, int h, int x, int y,
                   Uint8 r, Uint8 g, Uint8 b, float alpha) noexcept
{
    if (x < 0 || x >= w || y < 0 || y >= h || alpha <= 1e-4f) return;
    const float a = std::clamp(alpha, 0.0f, 1.0f);
    const std::size_t idx = static_cast<std::size_t>((y * w + x) * 4);
    const float dstA = rgba[idx + 3] / 255.0f;
    const float outA = a + dstA * (1.0f - a);
    if (outA <= 1e-5f) return;
    const float invOut = 1.0f / outA;
    rgba[idx + 0] = static_cast<Uint8>(std::clamp((r * a + rgba[idx + 0] * dstA * (1.0f - a)) * invOut, 0.0f, 255.0f));
    rgba[idx + 1] = static_cast<Uint8>(std::clamp((g * a + rgba[idx + 1] * dstA * (1.0f - a)) * invOut, 0.0f, 255.0f));
    rgba[idx + 2] = static_cast<Uint8>(std::clamp((b * a + rgba[idx + 2] * dstA * (1.0f - a)) * invOut, 0.0f, 255.0f));
    rgba[idx + 3] = static_cast<Uint8>(std::clamp(outA * 255.0f, 0.0f, 255.0f));
}

struct Label {
    std::string value;
    TextStyle style;
    std::shared_ptr<const PreparedText> prepared;

    SDL_FPoint size() const { return prepared ? prepared->size : SDL_FPoint{}; }
};

struct SvgTexture {
    Resource<SDL_Texture, SDL_DestroyTexture> texture;
    SDL_FPoint size{};
};

struct IconData {
    SvgIcon style;
    std::shared_ptr<const SvgTexture> raster;
};

struct BitmapData {
    BitmapSource source;
    ImageStyle style;
    std::shared_ptr<Bitmap> bitmap;
};

struct ViewportData {
    std::string id;
    ViewportRender render;
    ViewportStyle style;
    Label hint;
};

struct ButtonData {
    std::string id;
    Label label;
    std::function<void()> onClick;
    ButtonStyle style;
    std::shared_ptr<const SvgTexture> icon;
};

struct TextFieldData {
    std::string id;
    Label text;
    Label placeholder;
    std::function<void(std::string)> onValueChange;
    TextFieldStyle style;
    TTF_Font* font = nullptr;
    float lineHeight = 0.0f;
    struct IntegerRange {
        int minValue;
        int maxValue;
    };
    std::optional<IntegerRange> integerRange;
    Label clippedText;
};

struct TextAreaData {
    std::string id;
    std::string value;
    std::function<void(std::string)> onValueChange;
    TextAreaStyle style;
    TTF_Font* font = nullptr;
    Resource<TTF_Text, TTF_DestroyText> prepared;
    SDL_FPoint contentSize{};
    int preparedWrapWidth = -1;
};

struct SliderData {
    std::string id;
    float value = 0.0f;
    float minValue = 0.0f;
    float maxValue = 1.0f;
    std::function<void(float)> onValueChange;
    SliderStyle style;
};

struct DialData {
    std::string id;
    float value = 0.0f;
    float minValue = 0.0f;
    float maxValue = 1.0f;
    std::function<void(float)> onValueChange;
    DialStyle style;
    Label label;
    Label valueLabel;
    std::shared_ptr<Bitmap> knobTexture{};
};

struct SegmentedControlData {
    std::string id;
    std::vector<Label> segments;
    int selectedIndex = 0;
    std::function<void(int)> onSelect;
    SegmentedControlStyle style;
    float segmentWidth = 0.0f;
};

struct LinearLayoutData {
    Orientation orientation;
    LinearLayoutStyle style;
    std::vector<Node> children;
    std::shared_ptr<Bitmap> surfaceTexture;
};

struct DialogData {
    std::string id;
    DialogStyle style;
    std::function<void()> onDismiss;
    std::vector<Node> children;
    SDL_FRect cardBounds{};
};

struct Node {
    std::variant<Label, IconData, BitmapData, ViewportData, ButtonData, TextFieldData, TextAreaData, SliderData, DialData, SegmentedControlData, LinearLayoutData, DialogData> content;
    SDL_FPoint size{};
    SDL_FRect bounds{};
};

struct CompositionAccess {
    static void build(const Content& content, std::vector<Node>& nodes, const ColorScheme& scheme)
    {
        Composer composer(nodes, scheme);
        content(composer);
    }
};

bool sameColor(SDL_Color a, SDL_Color b)
{
    return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
}

SDL_Color blendToward(SDL_Color base, SDL_Color target, float amount)
{
    const auto mix = [&](Uint8 a, Uint8 b) {
        return static_cast<Uint8>(std::clamp(std::round(a + (b - a) * amount), 0.0f, 255.0f));
    };
    return {mix(base.r, target.r), mix(base.g, target.g), mix(base.b, target.b), base.a};
}

SDL_Color lighten(SDL_Color c, float amount) { return blendToward(c, {255, 255, 255, c.a}, amount); }
SDL_Color darken(SDL_Color c, float amount) { return blendToward(c, {0, 0, 0, c.a}, amount); }

} // namespace detail

using detail::Bitmap;
using detail::BitmapData;
using detail::BitmapSource;
using detail::ButtonData;
using detail::DialData;
using detail::DialogData;
using detail::IconData;
using detail::Label;
using detail::LinearLayoutData;
using detail::Node;
using detail::PreparedText;
using detail::Resource;
using detail::SegmentedControlData;
using detail::SliderData;
using detail::SvgTexture;
using detail::TextAreaData;
using detail::TextFieldData;
using detail::ViewportData;
using detail::check;

void Composer::Column(ColumnStyle style, const Content& children)
{
    LinearLayout(Orientation::Vertical, {style.spacing, style.padding, style.horizontalAlignment, std::move(style.surface)}, children);
}

void Composer::Row(LinearLayoutStyle style, const Content& children)
{
    LinearLayout(Orientation::Horizontal, style, children);
}

void Composer::LinearLayout(Orientation orientation, LinearLayoutStyle style, const Content& children)
{
    if (style.spacing < 0 || style.padding < 0) {
        throw std::invalid_argument("LinearLayout spacing and padding must be nonnegative.");
    }
    LinearLayoutData layout{orientation, style, {}};
    detail::CompositionAccess::build(children, layout.children, scheme_);
    nodes_.push_back({std::move(layout)});
}

void Composer::Theme(const ColorScheme& scheme, const Content& children)
{
    detail::CompositionAccess::build(children, nodes_, scheme);
}

void Composer::Text(std::string text, TextStyle style)
{
    if (detail::sameColor(style.color, TextStyle{}.color)) style.color = scheme_.onBackground;
    nodes_.push_back({Label{std::move(text), style, {}}});
}

void Composer::Icon(SvgIcon icon)
{
    nodes_.push_back({IconData{icon, {}}});
}

void Composer::Image(AssetView bitmap, ImageStyle style)
{
    if (!bitmap) throw std::invalid_argument("Image requires a bitmap asset.");
    nodes_.push_back({BitmapData{bitmap, style, {}}});
}

void Composer::Image(std::string path, ImageStyle style)
{
    if (path.empty()) throw std::invalid_argument("Image requires a bitmap path.");
    nodes_.push_back({BitmapData{std::move(path), style, {}}});
}

void Composer::Viewport(std::string id, ViewportRender render, ViewportStyle style)
{
    if (id.empty() || !render) throw std::invalid_argument("Viewport requires an ID and a render callback.");
    if (!style.sizeForWindow && (style.width <= 0 || style.height <= 0)) {
        throw std::invalid_argument("Viewport requires positive width and height or a sizeForWindow callback.");
    }
    if (scheme_.outlineless) style.border = {0, 0, 0, 0};
    Label hint{style.scrollHint, style.scrollHintStyle, {}};
    nodes_.push_back({ViewportData{std::move(id), std::move(render), std::move(style), std::move(hint)}});
}

void Composer::Button(std::string id, std::string label, std::function<void()> onClick, ButtonStyle style)
{
    if (id.empty() || !onClick) throw std::invalid_argument("Button requires an ID and a click handler.");
    if (style.horizontalPadding < 0 || style.verticalPadding < 0 || style.minWidth < 0 || style.minHeight < 0 ||
        style.iconSpacing < 0 || style.borderWidth < 0) {
        throw std::invalid_argument("Button padding, border width, icon spacing, and minimum width must be nonnegative.");
    }
    const ButtonStyle defaults;
    if (detail::sameColor(style.background, defaults.background)) style.background = scheme_.primary;
    if (scheme_.outlineless && style.border.a != 0) {
        style.border = {0, 0, 0, 0};
        if (style.background.a == 0) style.background = scheme_.surface;
    }
    if (style.background.a == 0) {
        const auto tint = style.border.a != 0 ? style.border : scheme_.outline;
        if (detail::sameColor(style.hovered, defaults.hovered)) style.hovered = {tint.r, tint.g, tint.b, 42};
        if (detail::sameColor(style.pressed, defaults.pressed)) style.pressed = {tint.r, tint.g, tint.b, 80};
    } else {
        if (detail::sameColor(style.hovered, defaults.hovered)) style.hovered = detail::lighten(style.background, 0.14f);
        if (detail::sameColor(style.pressed, defaults.pressed)) style.pressed = detail::darken(style.background, 0.16f);
    }
    if (detail::sameColor(style.label.color, defaults.label.color)) {
        style.label.color = style.background.a == 0 ? scheme_.onSurface : scheme_.onPrimary;
    }
    if (detail::sameColor(style.focus, defaults.focus)) style.focus = scheme_.focus;
    if (style.leadingIcon.asset && detail::sameColor(style.leadingIcon.tint, defaults.label.color)) {
        style.leadingIcon.tint = style.label.color;
    }
    nodes_.push_back({ButtonData{std::move(id), {std::move(label), style.label, {}}, std::move(onClick), style, {}}});
}

void Composer::TextField(std::string id, std::string value, std::function<void(std::string)> onValueChange,
                         TextFieldStyle style)
{
    if (id.empty() || !onValueChange) throw std::invalid_argument("TextField requires an ID and a change handler.");
    if (style.width <= 0 || style.height < 0 || style.horizontalPadding < 0 || style.verticalPadding < 0) {
        throw std::invalid_argument("TextField width must be positive and height and padding must be nonnegative.");
    }
    if (style.text.size <= 0 || style.placeholder.size <= 0) {
        throw std::invalid_argument("TextField text size must be positive.");
    }
    const TextFieldStyle defaults;
    if (detail::sameColor(style.text.color, defaults.text.color)) style.text.color = scheme_.onSurface;
    if (detail::sameColor(style.placeholder.color, defaults.placeholder.color)) {
        style.placeholder.color = scheme_.onSurfaceVariant;
    }
    if (detail::sameColor(style.background, defaults.background)) style.background = {0, 0, 0, 0};
    if (detail::sameColor(style.hovered, defaults.hovered)) {
        style.hovered = {scheme_.surface.r, scheme_.surface.g, scheme_.surface.b, 100};
    }
    if (detail::sameColor(style.border, defaults.border)) {
        style.border = scheme_.onSurfaceVariant;
    }
    if (detail::sameColor(style.focus, defaults.focus)) style.focus = scheme_.primary;
    if (detail::sameColor(style.cursor, defaults.cursor)) style.cursor = scheme_.onSurface;
    if (detail::sameColor(style.selection, defaults.selection)) {
        style.selection = {scheme_.primary.r, scheme_.primary.g, scheme_.primary.b, 140};
    }
    Label textLabel{std::move(value), style.text, {}};
    Label placeholderLabel{style.placeholderText, style.placeholder, {}};
    nodes_.push_back({TextFieldData{std::move(id), std::move(textLabel), std::move(placeholderLabel),
                                    std::move(onValueChange), std::move(style), nullptr, 0.0f, {}, {}}});
}

void Composer::TextField(std::string id, const MutableState<std::string>& state, TextFieldStyle style)
{
    TextField(std::move(id), state.get(), [state](std::string next) { state.set(std::move(next)); }, std::move(style));
}

void Composer::IntegerField(std::string id, const MutableState<std::string>& state, int minValue, int maxValue,
                            TextFieldStyle style)
{
    if (maxValue < minValue) throw std::invalid_argument("IntegerField maxValue must be at least minValue.");
    style.text.monospaced = true;
    style.text.letterSpacing = 0;
    style.placeholder.monospaced = true;
    TextField(std::move(id), state, std::move(style));
    std::get<TextFieldData>(nodes_.back().content).integerRange = TextFieldData::IntegerRange{minValue, maxValue};
}

void Composer::TextArea(std::string id, std::string value, TextAreaStyle style)
{
    style.readOnly = true;
    TextArea(std::move(id), std::move(value), {}, std::move(style));
}

void Composer::TextArea(std::string id, std::string value,
                        std::function<void(std::string)> onValueChange, TextAreaStyle style)
{
    if (id.empty()) throw std::invalid_argument("TextArea requires an ID.");
    if (!style.readOnly && !onValueChange) {
        throw std::invalid_argument("Editable TextArea requires an onValueChange handler (or set readOnly = true).");
    }
    if (!style.sizeForWindow && (style.width <= 0 || style.height <= 0)) {
        throw std::invalid_argument("TextArea requires positive width and height or sizeForWindow.");
    }
    if (style.horizontalPadding < 0 || style.verticalPadding < 0 ||
        style.text.size <= 0 || style.placeholder.size <= 0) {
        throw std::invalid_argument("TextArea padding must be nonnegative and text size positive.");
    }
    const TextAreaStyle defaults;
    if (detail::sameColor(style.text.color, defaults.text.color)) style.text.color = scheme_.onSurface;
    if (detail::sameColor(style.placeholder.color, defaults.placeholder.color)) {
        style.placeholder.color = scheme_.onSurfaceVariant;
    }
    if (detail::sameColor(style.background, defaults.background)) {
        style.background = scheme_.outlineless ? detail::darken(scheme_.surface, 0.35f) : scheme_.surface;
    }
    if (detail::sameColor(style.border, defaults.border)) {
        style.border = scheme_.outlineless ? SDL_Color{0, 0, 0, 0} : scheme_.outline;
    }
    if (detail::sameColor(style.focus, defaults.focus)) style.focus = scheme_.primary;
    if (detail::sameColor(style.scrollbarTrack, defaults.scrollbarTrack)) {
        style.scrollbarTrack = {scheme_.surfaceVariant.r, scheme_.surfaceVariant.g, scheme_.surfaceVariant.b, 120};
    }
    if (detail::sameColor(style.scrollbarThumb, defaults.scrollbarThumb)) {
        style.scrollbarThumb = {scheme_.primary.r, scheme_.primary.g, scheme_.primary.b, 180};
    }
    nodes_.push_back({TextAreaData{std::move(id), std::move(value), std::move(onValueChange),
                                   std::move(style), nullptr, {}, {}, -1}});
}

void Composer::TextArea(std::string id, const MutableState<std::string>& state, TextAreaStyle style)
{
    TextArea(std::move(id), state.get(), [state](std::string next) { state.set(std::move(next)); }, std::move(style));
}

void Composer::Slider(std::string id, float value, float minValue, float maxValue,
                      std::function<void(float)> onValueChange, SliderStyle style)
{
    if (id.empty() || !onValueChange) throw std::invalid_argument("Slider requires an ID and a change handler.");
    if (!(maxValue > minValue)) throw std::invalid_argument("Slider maxValue must be greater than minValue.");
    if (style.width <= 0 || style.height <= 0 || style.trackHeight <= 0 || style.thumbRadius <= 0 ||
        style.step < 0.0f) {
        throw std::invalid_argument("Slider dimensions must be positive and step must be nonnegative.");
    }
    const SliderStyle defaults;
    if (detail::sameColor(style.track, defaults.track)) style.track = scheme_.surfaceVariant;
    if (detail::sameColor(style.activeTrack, defaults.activeTrack)) style.activeTrack = scheme_.primary;
    if (detail::sameColor(style.thumb, defaults.thumb)) style.thumb = scheme_.secondary;
    if (detail::sameColor(style.thumbHovered, defaults.thumbHovered)) style.thumbHovered = detail::lighten(style.thumb, 0.12f);
    if (detail::sameColor(style.thumbPressed, defaults.thumbPressed)) style.thumbPressed = scheme_.primary;
    if (detail::sameColor(style.focus, defaults.focus)) style.focus = scheme_.focus;
    nodes_.push_back({SliderData{std::move(id), value, minValue, maxValue, std::move(onValueChange), style}});
}

void Composer::Slider(std::string id, const MutableState<float>& state, float minValue, float maxValue,
                      SliderStyle style)
{
    Slider(std::move(id), state.get(), minValue, maxValue, [state](float next) { state.set(next); }, style);
}

void Composer::Dial(std::string id, float value, float minValue, float maxValue,
                    std::function<void(float)> onValueChange, DialStyle style)
{
    if (id.empty() || !onValueChange) throw std::invalid_argument("Dial requires an ID and a change handler.");
    if (!(maxValue > minValue)) throw std::invalid_argument("Dial maxValue must be greater than minValue.");
    if (style.size <= 0 || style.cellHeight <= 0 || style.cellWidth < 0 || style.arcThickness <= 0 || style.step < 0.0f ||
        style.dragSensitivity <= 0.0f || style.fineMultiplier <= 0.0f || style.spacingScale <= 0.0f) {
        throw std::invalid_argument("Dial dimensions and sensitivity must be positive and step nonnegative.");
    }
    if (style.enumCount >= 2) {
        style.step = (maxValue - minValue) / (style.enumCount - 1);
        const float index = std::round((std::clamp(value, minValue, maxValue) - minValue) / style.step);
        value = minValue + index * style.step;
    }
    const DialStyle defaults;
    if (detail::sameColor(style.labelStyle.color, defaults.labelStyle.color)) {
        style.labelStyle.color = scheme_.onSurfaceVariant;
    }
    if (detail::sameColor(style.valueStyle.color, defaults.valueStyle.color)) {
        style.valueStyle.color = scheme_.onSurface;
    }
    if (detail::sameColor(style.cardBackground, defaults.cardBackground)) {
        style.cardBackground = {0, 0, 0, 0};
    }
    if (detail::sameColor(style.headerBackground, defaults.headerBackground)) {
        style.headerBackground = {0, 0, 0, 0};
    }
    if (detail::sameColor(style.border, defaults.border)) {
        style.border = scheme_.onSurfaceVariant;
    }
    if (detail::sameColor(style.track, defaults.track)) style.track = scheme_.surfaceVariant;
    if (detail::sameColor(style.activeTrack, defaults.activeTrack)) style.activeTrack = scheme_.primary;
    if (detail::sameColor(style.knob, defaults.knob)) style.knob = {0, 0, 0, 0};
    if (detail::sameColor(style.indicator, defaults.indicator)) style.indicator = scheme_.secondary;
    if (detail::sameColor(style.indicatorHovered, defaults.indicatorHovered)) {
        style.indicatorHovered = detail::lighten(style.indicator, 0.35f);
    }
    if (detail::sameColor(style.focus, defaults.focus)) style.focus = scheme_.focus;
    Label topLabel{style.label, style.labelStyle, {}};
    Label bottomValue{style.valueText, style.valueStyle, {}};
    nodes_.push_back({DialData{std::move(id), value, minValue, maxValue, std::move(onValueChange),
                               std::move(style), std::move(topLabel), std::move(bottomValue)}});
}

void Composer::Dial(std::string id, const MutableState<float>& state, float minValue, float maxValue,
                    DialStyle style)
{
    Dial(std::move(id), state.get(), minValue, maxValue, [state](float next) { state.set(next); }, style);
}

void Composer::SegmentedControl(std::string id, std::vector<std::string> options, int selectedIndex,
                                std::function<void(int)> onSelect, SegmentedControlStyle style)
{
    if (id.empty() || !onSelect || options.empty()) {
        throw std::invalid_argument("SegmentedControl requires an ID, options, and a selection handler.");
    }
    if (style.horizontalPadding < 0 || style.verticalPadding < 0 || style.minSegmentWidth < 0 ||
        style.padding < 0 || style.label.size <= 0) {
        throw std::invalid_argument("SegmentedControl dimensions must be valid.");
    }
    const SegmentedControlStyle defaults;
    if (detail::sameColor(style.label.color, defaults.label.color)) style.label.color = scheme_.onSurface;
    if (detail::sameColor(style.container, defaults.container)) style.container = scheme_.surface;
    if (detail::sameColor(style.border, defaults.border)) {
        style.border = scheme_.outlineless ? SDL_Color{0, 0, 0, 0} : scheme_.outline;
    }
    if (detail::sameColor(style.divider, defaults.divider)) {
        style.divider = {scheme_.outline.r, scheme_.outline.g, scheme_.outline.b, 140};
    }
    if (detail::sameColor(style.selectedBackground, defaults.selectedBackground)) style.selectedBackground = scheme_.primary;
    if (detail::sameColor(style.selectedText, defaults.selectedText)) style.selectedText = scheme_.onPrimary;
    if (detail::sameColor(style.hoveredBackground, defaults.hoveredBackground)) {
        style.hoveredBackground = {scheme_.outline.r, scheme_.outline.g, scheme_.outline.b, 48};
    }
    if (detail::sameColor(style.focus, defaults.focus)) style.focus = scheme_.focus;

    const int clamped = std::clamp(selectedIndex, 0, static_cast<int>(options.size()) - 1);
    std::vector<Label> segments;
    segments.reserve(options.size());
    for (int i = 0; i < static_cast<int>(options.size()); ++i) {
        TextStyle segText = style.label;
        if (i == clamped) segText.color = style.selectedText;
        segments.push_back({std::move(options[static_cast<std::size_t>(i)]), segText, {}});
    }
    nodes_.push_back({SegmentedControlData{std::move(id), std::move(segments), clamped, std::move(onSelect), style, 0.0f}});
}

void Composer::SegmentedControl(std::string id, std::vector<std::string> options,
                                const MutableState<int>& selectedIndex, SegmentedControlStyle style)
{
    SegmentedControl(std::move(id), std::move(options), selectedIndex.get(),
                     [selectedIndex](int next) { selectedIndex.set(next); }, style);
}

void Composer::Dialog(std::string id, const Content& children, DialogStyle style, std::function<void()> onDismiss)
{
    if (id.empty()) throw std::invalid_argument("Dialog requires an ID.");
    if (style.width <= 0 || style.padding < 0 || style.spacing < 0 || style.borderWidth < 0) {
        throw std::invalid_argument("Dialog width must be positive and padding/spacing/border must be nonnegative.");
    }
    const DialogStyle defaults;
    if (detail::sameColor(style.background, defaults.background)) style.background = scheme_.surface;
    if (detail::sameColor(style.border, defaults.border)) style.border = scheme_.outline;
    DialogData data{std::move(id), style, std::move(onDismiss), {}, {}};
    if (children) {
        Composer nested(data.children, scheme_);
        children(nested);
    }
    nodes_.push_back({std::move(data)});
}

namespace {

#ifdef _WIN32
class ScopedHint {
public:
    ScopedHint(const char* name, const char* value) : name_(name)
    {
        if (const char* previous = SDL_GetHint(name)) previous_ = previous;
        check(SDL_SetHintWithPriority(name, value, SDL_HINT_OVERRIDE), "SDL_SetHintWithPriority");
    }

    ~ScopedHint()
    {
        SDL_ResetHint(name_);
        if (previous_ && (!SDL_GetHint(name_) || *previous_ != SDL_GetHint(name_))) {
            SDL_SetHintWithPriority(name_, previous_->c_str(), SDL_HINT_OVERRIDE);
        }
    }

private:
    const char* name_;
    std::optional<std::string> previous_;
};

class EditorWindowClass {
public:
    EditorWindowClass()
    {
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, name, &module)) {
            throw std::runtime_error("Could not get the Layerlive module handle.");
        }
        WNDCLASSW wc{};
        wc.lpfnWndProc = windowProc;
        wc.hInstance = module;
        wc.lpszClassName = name;
        if (!RegisterClassW(&wc)) throw std::runtime_error("Could not register the Layerlive editor class.");
    }

    ~EditorWindowClass() { UnregisterClassW(name, module); }

    static constexpr wchar_t name[] = L"LayerliveEditor";
    HINSTANCE module = nullptr;

private:
    static LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        if (message == WM_LBUTTONDOWN || message == WM_MBUTTONDOWN) SetFocus(window);
        return DefWindowProcW(window, message, wParam, lParam);
    }
};

std::shared_ptr<EditorWindowClass> editorWindowClass()
{
    static std::weak_ptr<EditorWindowClass> registered;
    auto windowClass = registered.lock();
    if (!windowClass) {
        windowClass = std::make_shared<EditorWindowClass>();
        registered = windowClass;
    }
    return windowClass;
}

class Win32Editor {
public:
    Win32Editor(void* parentHwnd, const WindowOptions& options)
    {
        if (!parentHwnd) return;
        const auto parent = static_cast<HWND>(parentHwnd);
        DWORD process = 0;
        const DWORD thread = GetWindowThreadProcessId(parent, &process);
        if (thread != GetCurrentThreadId() || process != GetCurrentProcessId()) {
            throw std::invalid_argument("The editor parent must be a valid HWND on the current UI thread.");
        }
        if (options.width <= 0 || options.height <= 0) {
            throw std::invalid_argument("Editor dimensions must be positive.");
        }
        windowClass_ = editorWindowClass();
        child_.reset(CreateWindowExW(0, windowClass_->name, L"", WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
                                    0, 0, options.width, options.height, parent, nullptr,
                                    windowClass_->module, nullptr));
        if (!child_) throw std::runtime_error("Could not create the Layerlive editor child window.");

        // SDL's default class uses the host executable's module and can collide with another SDL copy.
        SDL_SetMainReady();
        check(SDL_RegisterApp("LayerliveSDL", 0, windowClass_->module), "SDL_RegisterApp");
    }

    ~Win32Editor()
    {
        if (child_) SDL_UnregisterApp();
    }

    HWND hwnd() const { return child_.get(); }

    void attachInput(SDL_WindowID id)
    {
        id_ = id;
        if (!SetWindowSubclass(hwnd(), inputProc, 0, reinterpret_cast<DWORD_PTR>(this))) {
            throw std::runtime_error("Could not attach native input to the Layerlive editor.");
        }
    }

    void detachInput() { RemoveWindowSubclass(hwnd(), inputProc, 0); }
    void clearQueuedText() { text_.clear(); }

    SDL_Window* wrap() const
    {
        const auto properties = SDL_CreateProperties();
        check(properties != 0, "SDL_CreateProperties");
        const bool configured = SDL_SetPointerProperty(properties, SDL_PROP_WINDOW_CREATE_WIN32_HWND_POINTER, hwnd()) &&
                                SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, true);
        auto* window = configured ? SDL_CreateWindowWithProperties(properties) : nullptr;
        SDL_DestroyProperties(properties);
        check(window != nullptr, "SDL_CreateWindowWithProperties for the Win32 editor");
        return window;
    }

private:
    static SDL_Keycode keycode(WPARAM key)
    {
        if (key >= 'A' && key <= 'Z') return SDLK_A + static_cast<SDL_Keycode>(key - 'A');
        switch (key) {
        case VK_BACK: return SDLK_BACKSPACE;
        case VK_DELETE: return SDLK_DELETE;
        case VK_DOWN: return SDLK_DOWN;
        case VK_END: return SDLK_END;
        case VK_ESCAPE: return SDLK_ESCAPE;
        case VK_HOME: return SDLK_HOME;
        case VK_LEFT: return SDLK_LEFT;
        case VK_RETURN: return SDLK_RETURN;
        case VK_RIGHT: return SDLK_RIGHT;
        case VK_SPACE: return SDLK_SPACE;
        case VK_TAB: return SDLK_TAB;
        case VK_UP: return SDLK_UP;
        default: return SDLK_UNKNOWN;
        }
    }

    void queueText(WCHAR codeUnit)
    {
        if (IS_HIGH_SURROGATE(codeUnit)) {
            highSurrogate_ = codeUnit;
            return;
        }
        const WCHAR utf16[]{highSurrogate_ ? highSurrogate_ : codeUnit, highSurrogate_ ? codeUnit : WCHAR{0}};
        const int length = highSurrogate_ ? 2 : 1;
        highSurrogate_ = 0;
        if (codeUnit < 32 || codeUnit == 127) return;

        char utf8[4];
        const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, utf16, length,
                                              utf8, sizeof(utf8), nullptr, nullptr);
        if (bytes == 0) return;
        text_.emplace_back(utf8, bytes);
        SDL_Event event{};
        event.type = SDL_EVENT_TEXT_INPUT;
        event.text.windowID = id_;
        event.text.text = text_.back().c_str();
        if (!SDL_PushEvent(&event)) text_.pop_back();
    }

    static LRESULT CALLBACK inputProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                      UINT_PTR, DWORD_PTR data) noexcept
    {
        auto& editor = *reinterpret_cast<Win32Editor*>(data);
        // SDL's Win32 backend associates keyboard input with a foreground HWND. A child
        // receives native focus while its host remains the foreground window.
        switch (message) {
        case WM_SETFOCUS:
        case WM_KILLFOCUS: {
            editor.highSurrogate_ = 0;
            SDL_Event event{};
            event.type = message == WM_SETFOCUS ? SDL_EVENT_WINDOW_FOCUS_GAINED : SDL_EVENT_WINDOW_FOCUS_LOST;
            event.window.windowID = editor.id_;
            SDL_PushEvent(&event);
            break;
        }
        case WM_KEYDOWN: {
            const auto key = keycode(wParam);
            if (key == SDLK_UNKNOWN) break;
            SDL_Event event{};
            event.type = SDL_EVENT_KEY_DOWN;
            event.key.windowID = editor.id_;
            event.key.key = key;
            event.key.repeat = (lParam & (1L << 30)) != 0;
            if (GetKeyState(VK_SHIFT) < 0) event.key.mod |= SDL_KMOD_SHIFT;
            if (GetKeyState(VK_CONTROL) < 0) event.key.mod |= SDL_KMOD_CTRL;
            if (GetKeyState(VK_MENU) < 0) event.key.mod |= SDL_KMOD_ALT;
            SDL_PushEvent(&event);
            return 0;
        }
        case WM_CHAR:
            try {
                editor.queueText(static_cast<WCHAR>(wParam));
            } catch (...) {
                SDL_LogError(SDL_LOG_CATEGORY_INPUT, "Could not queue Win32 editor text input.");
            }
            return 0;
        }
        return DefSubclassProc(hwnd, message, wParam, lParam);
    }

    std::shared_ptr<EditorWindowClass> windowClass_;
    Resource<std::remove_pointer_t<HWND>, DestroyWindow> child_;
    SDL_WindowID id_ = 0;
    WCHAR highSurrogate_ = 0;
    std::deque<std::string> text_;
};
#endif

struct SdlWindowDeleter {
    bool embedded;

    void operator()(SDL_Window* window) const
    {
        if (!embedded) {
            SDL_DestroyWindow(window);
            return;
        }

        SDL_FilterEvents(discardWindowEvents, window);
        auto id = SDL_GetWindowID(window);
        SDL_DestroyWindow(window);
        SDL_FilterEvents(discardDestroyedEvent, &id);
    }

private:
    static bool SDLCALL discardWindowEvents(void* data, SDL_Event* event)
    {
        return SDL_GetWindowFromEvent(event) != data;
    }

    static bool SDLCALL discardDestroyedEvent(void* data, SDL_Event* event)
    {
        return event->type != SDL_EVENT_WINDOW_DESTROYED || event->window.windowID != *static_cast<SDL_WindowID*>(data);
    }
};

struct SdlRuntime {
    explicit SdlRuntime(bool embedded)
    {
#ifdef _WIN32
        if (embedded && !SDL_WasInit(SDL_INIT_VIDEO)) {
            // An empty value keeps SDL 3.2's Win32 backend from setting the process DPI policy.
            ScopedHint dpi("SDL_WINDOWS_DPI_AWARENESS", "");
            check(SDL_InitSubSystem(SDL_INIT_VIDEO), "SDL_InitSubSystem");
        } else
#else
        (void)embedded;
#endif
        {
            check(SDL_InitSubSystem(SDL_INIT_VIDEO), "SDL_InitSubSystem");
        }
        if (!TTF_Init()) {
            const std::string error = SDL_GetError();
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
            throw std::runtime_error("TTF_Init failed: " + error);
        }
    }

    ~SdlRuntime()
    {
        TTF_Quit();
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
};

struct Typeface {
    Resource<SDL_IOStream, SDL_CloseIO> stream;
    Resource<TTF_Font, TTF_CloseFont> font;
};

struct CachedIcon {
    AssetView asset;
    int size;
    std::weak_ptr<const SvgTexture> raster;
};

struct CachedBitmap {
    BitmapSource source;
    std::weak_ptr<Bitmap> bitmap;
};

float buttonIconSpacing(const ButtonData& button)
{
    return button.icon && !button.label.value.empty() ? static_cast<float>(button.style.iconSpacing) : 0.0f;
}

SDL_FPoint buttonContentSize(const ButtonData& button)
{
    auto size = button.label.size();
    if (button.icon) {
        size.x += button.icon->size.x + buttonIconSpacing(button);
        size.y = std::max(size.y, button.icon->size.y);
    }
    return size;
}

float align(Alignment alignment, float available, float occupied)
{
    const float remaining = std::max(0.0f, available - occupied);
    switch (alignment) {
    case Alignment::Start: return 0.0f;
    case Alignment::Center: return remaining / 2.0f;
    case Alignment::End: return remaining;
    }
    return 0.0f;
}

// Convert between window coordinates and the main/cross axes of the layout.
SDL_FPoint orient(SDL_FPoint point, Orientation orientation)
{
    return orientation == Orientation::Horizontal ? point : SDL_FPoint{point.y, point.x};
}

SDL_FPoint linearSize(const std::vector<Node>& children, Orientation orientation, const LinearLayoutStyle& style)
{
    SDL_FPoint axes{};
    for (const auto& child : children) {
        const auto childAxes = orient(child.size, orientation);
        axes.x += childAxes.x;
        axes.y = std::max(axes.y, childAxes.y);
    }
    if (!children.empty()) {
        axes.x += static_cast<float>(children.size() - 1) * static_cast<float>(style.spacing);
    }
    const float inset = 2.0f * static_cast<float>(style.padding);
    return orient({axes.x + inset, axes.y + inset}, orientation);
}

void measureWindowImages(std::vector<Node>& children, WindowSize size)
{
    for (auto& child : children) {
        if (const auto* image = std::get_if<BitmapData>(&child.content); image && image->style.sizeForWindow) {
            child.size = detail::imageSize(image->bitmap->size(), image->style.sizeForWindow(size));
        } else if (const auto* viewport = std::get_if<ViewportData>(&child.content); viewport && viewport->style.sizeForWindow) {
            const auto requested = viewport->style.sizeForWindow(size);
            child.size = {static_cast<float>(std::max(1, requested.width)),
                          static_cast<float>(std::max(1, requested.height))};
        } else if (const auto* area = std::get_if<TextAreaData>(&child.content); area && area->style.sizeForWindow) {
            const auto requested = area->style.sizeForWindow(size);
            child.size = {static_cast<float>(std::max(1, requested.width)),
                          static_cast<float>(std::max(1, requested.height))};
        } else if (auto* layout = std::get_if<LinearLayoutData>(&child.content)) {
            measureWindowImages(layout->children, size);
            child.size = linearSize(layout->children, layout->orientation, layout->style);
            child.size.x = std::max(child.size.x, static_cast<float>(layout->style.surface.minWidth));
            child.size.y = std::max(child.size.y, static_cast<float>(layout->style.surface.minHeight));
        } else if (auto* dlg = std::get_if<DialogData>(&child.content)) {
            measureWindowImages(dlg->children, size);
            child.size = {0.0f, 0.0f};
        }
    }
}

void placeLinear(std::vector<Node>& children, Orientation orientation, const LinearLayoutStyle& style,
                 SDL_FRect bounds)
{
    const float padding = static_cast<float>(style.padding);
    const auto origin = orient({bounds.x, bounds.y}, orientation);
    const float crossSpace = orient({bounds.w, bounds.h}, orientation).y - 2.0f * padding;
    if (style.surface.onBounds) style.surface.onBounds(bounds);
    float extra = 0;
    if (orientation == Orientation::Vertical && style.surface.minHeight > 0 && !children.empty()) {
        const float natural = linearSize(children, orientation, style).y;
        extra = std::max(0.0f, bounds.h - natural) / static_cast<float>(children.size());
    }
    float along = origin.x + padding;
    for (auto& child : children) {
        const auto size = orient(child.size, orientation);
        const float cross = origin.y + padding + align(style.crossAxisAlignment, crossSpace, size.y);
        const auto position = orient({along, cross}, orientation);
        child.bounds = {position.x, position.y, child.size.x, child.size.y};
        if (auto* layout = std::get_if<LinearLayoutData>(&child.content)) {
            placeLinear(layout->children, layout->orientation, layout->style, child.bounds);
        }
        along += size.x + static_cast<float>(style.spacing) + extra;
    }
}

SDL_FRect pixelBounds(SDL_FRect bounds)
{
    return {SDL_floorf(bounds.x), SDL_floorf(bounds.y), bounds.w, bounds.h};
}

bool isCoalescableEvent(Uint32 type)
{
    return type == SDL_EVENT_MOUSE_MOTION ||
           type == SDL_EVENT_WINDOW_RESIZED ||
           type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
           type == SDL_EVENT_WINDOW_EXPOSED ||
           type == SDL_EVENT_WINDOW_MOVED;
}

bool isUtf8Continuation(unsigned char byte)
{
    return (byte & 0xC0) == 0x80;
}

std::size_t clampUtf8(const std::string& text, std::size_t pos)
{
    if (pos >= text.size()) return text.size();
    while (pos > 0 && isUtf8Continuation(static_cast<unsigned char>(text[pos]))) --pos;
    return pos;
}

std::size_t prevUtf8(const std::string& text, std::size_t pos)
{
    pos = clampUtf8(text, pos);
    if (pos == 0) return 0;
    --pos;
    while (pos > 0 && isUtf8Continuation(static_cast<unsigned char>(text[pos]))) --pos;
    return pos;
}

std::size_t nextUtf8(const std::string& text, std::size_t pos)
{
    pos = clampUtf8(text, pos);
    if (pos >= text.size()) return text.size();
    ++pos;
    while (pos < text.size() && isUtf8Continuation(static_cast<unsigned char>(text[pos]))) ++pos;
    return pos;
}

float measurePrefix(TTF_Font* font, const std::string& text, std::size_t bytes)
{
    if (!font || bytes == 0 || text.empty()) return 0.0f;
    int width = 0;
    int height = 0;
    check(TTF_GetStringSize(font, text.data(), std::min(bytes, text.size()), &width, &height),
          "TTF_GetStringSize");
    return static_cast<float>(width);
}

std::size_t hitTestText(TTF_Font* font, const std::string& text, float localX)
{
    if (!font || text.empty() || localX <= 0.0f) return 0;
    std::vector<std::size_t> offsets;
    offsets.reserve(text.size() + 1);
    for (std::size_t i = 0; i < text.size(); i = nextUtf8(text, i)) {
        offsets.push_back(i);
    }
    offsets.push_back(text.size());

    std::size_t low = 0;
    std::size_t high = offsets.size() - 1;
    while (low < high) {
        const std::size_t mid = low + (high - low) / 2;
        if (measurePrefix(font, text, offsets[mid]) < localX) low = mid + 1;
        else high = mid;
    }
    if (low == 0) return 0;
    const float rightDist = std::abs(measurePrefix(font, text, offsets[low]) - localX);
    const float leftDist = std::abs(localX - measurePrefix(font, text, offsets[low - 1]));
    return leftDist <= rightDist ? offsets[low - 1] : offsets[low];
}

std::string stripLineBreaks(const char* text)
{
    if (!text) return {};
    std::string out;
    for (const char* p = text; *p != '\0'; ++p) {
        if (*p != '\r' && *p != '\n') out.push_back(*p);
    }
    return out;
}

float quantizeSlider(float raw, float minValue, float maxValue, float step)
{
    float clamped = std::clamp(raw, minValue, maxValue);
    if (step > 0.0f) {
        const float steps = std::round((clamped - minValue) / step);
        clamped = std::clamp(minValue + steps * step, minValue, maxValue);
    }
    return clamped;
}

float sliderValueFromX(const SliderData& slider, SDL_FRect bounds, float x)
{
    const float radius = static_cast<float>(slider.style.thumbRadius);
    const float trackLeft = bounds.x + radius;
    const float trackWidth = std::max(1.0f, bounds.w - 2.0f * radius);
    const float t = std::clamp((x - trackLeft) / trackWidth, 0.0f, 1.0f);
    return quantizeSlider(slider.minValue + t * (slider.maxValue - slider.minValue),
                          slider.minValue, slider.maxValue, slider.style.step);
}

void drawFilledCircle(SDL_Renderer* renderer, float cx, float cy, float radius, SDL_Color c)
{
    if (radius <= 0.0f || c.a == 0) return;
    constexpr int segments = 48;
    constexpr float feather = 1.0f;
    const float innerR = std::max(0.0f, radius - feather * 0.5f);
    const float outerR = radius + feather * 0.5f;
    const SDL_FColor fc{c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f};
    const SDL_FColor zero{fc.r, fc.g, fc.b, 0.0f};

    // Vertex 0: center; [1..segments]: inner opaque ring; [segments+1..2*segments]: outer AA ring.
    SDL_Vertex vertices[1 + segments * 2]{};
    vertices[0].position = {cx, cy};
    vertices[0].color = fc;
    constexpr float twoPi = 6.28318530717958647692f;
    for (int i = 0; i < segments; ++i) {
        const float angle = twoPi * static_cast<float>(i) / static_cast<float>(segments);
        const float cs = std::cos(angle);
        const float sn = std::sin(angle);
        vertices[1 + i].position = {cx + cs * innerR, cy + sn * innerR};
        vertices[1 + i].color = fc;
        vertices[1 + segments + i].position = {cx + cs * outerR, cy + sn * outerR};
        vertices[1 + segments + i].color = zero;
    }

    int indices[segments * 9]{};
    for (int i = 0; i < segments; ++i) {
        const int next = (i + 1) % segments;
        const int in0 = 1 + i;
        const int in1 = 1 + next;
        const int out0 = 1 + segments + i;
        const int out1 = 1 + segments + next;
        const int base = i * 9;
        // Core fan triangle
        indices[base + 0] = 0;
        indices[base + 1] = in0;
        indices[base + 2] = in1;
        // 1px outer AA fringe quad
        indices[base + 3] = in0;
        indices[base + 4] = out0;
        indices[base + 5] = in1;
        indices[base + 6] = in1;
        indices[base + 7] = out0;
        indices[base + 8] = out1;
    }
    check(SDL_RenderGeometry(renderer, nullptr, vertices, 1 + segments * 2, indices, segments * 9),
          "SDL_RenderGeometry (aa circle)");
}

void drawArc(SDL_Renderer* renderer, float cx, float cy, float innerR, float outerR,
             float startRad, float endRad, SDL_Color c, bool roundCaps = false)
{
    if (endRad <= startRad || outerR <= innerR || c.a == 0) return;
    constexpr int maxSegments = 72;
    const float span = endRad - startRad;
    const int segments = std::max(6, static_cast<int>(std::ceil(span / 6.28318530718f * maxSegments)));
    const float thickness = outerR - innerR;
    const float feather = std::min(1.0f, thickness * 0.45f);
    const float r0 = std::max(0.0f, innerR - feather * 0.5f);
    const float r1 = innerR + feather * 0.5f;
    const float r2 = outerR - feather * 0.5f;
    const float r3 = outerR + feather * 0.5f;

    const SDL_FColor fc{c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f};
    const SDL_FColor zero{fc.r, fc.g, fc.b, 0.0f};

    // 4 radial rings per step: inner-AA(0), inner-solid(1), outer-solid(2), outer-AA(3).
    std::vector<SDL_Vertex> vertices(static_cast<std::size_t>(segments + 1) * 4);
    std::vector<int> indices(static_cast<std::size_t>(segments) * 18);
    for (int i = 0; i <= segments; ++i) {
        const float a = startRad + span * (static_cast<float>(i) / static_cast<float>(segments));
        const float cs = std::cos(a);
        const float sn = std::sin(a);
        const auto idx = static_cast<std::size_t>(i * 4);
        vertices[idx + 0] = {{cx + cs * r0, cy + sn * r0}, zero, {}};
        vertices[idx + 1] = {{cx + cs * r1, cy + sn * r1}, fc, {}};
        vertices[idx + 2] = {{cx + cs * r2, cy + sn * r2}, fc, {}};
        vertices[idx + 3] = {{cx + cs * r3, cy + sn * r3}, zero, {}};
    }
    for (int i = 0; i < segments; ++i) {
        const int v0 = i * 4;
        const int v1 = (i + 1) * 4;
        const auto base = static_cast<std::size_t>(i * 18);
        for (int strip = 0; strip < 3; ++strip) {
            const auto s = base + static_cast<std::size_t>(strip * 6);
            indices[s + 0] = v0 + strip;
            indices[s + 1] = v0 + strip + 1;
            indices[s + 2] = v1 + strip;
            indices[s + 3] = v0 + strip + 1;
            indices[s + 4] = v1 + strip + 1;
            indices[s + 5] = v1 + strip;
        }
    }
    check(SDL_RenderGeometry(renderer, nullptr, vertices.data(), static_cast<int>(vertices.size()),
                             indices.data(), static_cast<int>(indices.size())),
          "SDL_RenderGeometry (aa arc)");

    if (roundCaps) {
        const float midR = (innerR + outerR) * 0.5f;
        const float capR = thickness * 0.5f;
        drawFilledCircle(renderer, cx + std::cos(startRad) * midR, cy + std::sin(startRad) * midR, capR, c);
        drawFilledCircle(renderer, cx + std::cos(endRad) * midR, cy + std::sin(endRad) * midR, capR, c);
    }
}

void drawThickLine(SDL_Renderer* renderer, float x1, float y1, float x2, float y2, float thickness, SDL_Color c)
{
    const float dx = x2 - x1;
    const float dy = y2 - y1;
    const float len = std::hypot(dx, dy);
    if (len <= 0.001f || thickness <= 0.0f || c.a == 0) return;
    const float ux = -dy / len;
    const float uy = dx / len;
    const float feather = 1.0f;
    const float innerHalf = std::max(0.0f, thickness * 0.5f - feather * 0.5f);
    const float outerHalf = thickness * 0.5f + feather * 0.5f;

    const SDL_FColor fc{c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f};
    const SDL_FColor zero{fc.r, fc.g, fc.b, 0.0f};

    // 4 parallel rails: left-AA(0), left-solid(1), right-solid(2), right-AA(3)
    const float offsets[4] = {-outerHalf, -innerHalf, innerHalf, outerHalf};
    const SDL_FColor colors[4] = {zero, fc, fc, zero};
    SDL_Vertex verts[8]{};
    for (int i = 0; i < 4; ++i) {
        verts[i]     = {{x1 + ux * offsets[i], y1 + uy * offsets[i]}, colors[i], {}};
        verts[4 + i] = {{x2 + ux * offsets[i], y2 + uy * offsets[i]}, colors[i], {}};
    }
    int indices[18]{};
    for (int strip = 0; strip < 3; ++strip) {
        const int s = strip * 6;
        indices[s + 0] = strip;
        indices[s + 1] = strip + 1;
        indices[s + 2] = 4 + strip;
        indices[s + 3] = strip + 1;
        indices[s + 4] = 4 + strip + 1;
        indices[s + 5] = 4 + strip;
    }
    check(SDL_RenderGeometry(renderer, nullptr, verts, 8, indices, 18), "SDL_RenderGeometry (aa line)");

    const float capR = thickness * 0.5f;
    drawFilledCircle(renderer, x1, y1, capR, c);
    drawFilledCircle(renderer, x2, y2, capR, c);
}

struct TextEditState {
    std::size_t caret = 0;
    std::size_t anchor = 0;
    float scrollX = 0.0f;
};

constexpr float kDialTextPadding = 4.0f;
constexpr float kDialTextGap = 8.0f;

const std::string& interactiveId(const Node& node)
{
    if (const auto* viewport = std::get_if<ViewportData>(&node.content)) return viewport->id;
    if (const auto* button = std::get_if<ButtonData>(&node.content)) return button->id;
    if (const auto* field = std::get_if<TextFieldData>(&node.content)) return field->id;
    if (const auto* area = std::get_if<TextAreaData>(&node.content)) return area->id;
    if (const auto* slider = std::get_if<SliderData>(&node.content)) return slider->id;
    if (const auto* dial = std::get_if<DialData>(&node.content)) return dial->id;
    return std::get<SegmentedControlData>(node.content).id;
}

int segmentIndexAt(const SegmentedControlData& seg, SDL_FRect bounds, float x)
{
    if (seg.segments.empty() || seg.segmentWidth <= 0.0f) return -1;
    const float pad = static_cast<float>(seg.style.padding);
    const float localX = x - (bounds.x + pad);
    if (localX < 0.0f) return 0;
    const int idx = static_cast<int>(localX / seg.segmentWidth);
    return std::clamp(idx, 0, static_cast<int>(seg.segments.size()) - 1);
}

} // namespace

struct Window::Impl {
    explicit Impl(const WindowOptions& settings, void* parentHwnd = nullptr)
        :
#ifdef _WIN32
          nativeEditor(parentHwnd, settings),
#endif
          embedded(parentHwnd != nullptr), runtime(embedded), options(settings), window(nullptr, {embedded})
    {
#ifdef _WIN32
        if (embedded) {
            window.reset(nativeEditor.wrap());
        } else
#endif
        {
            window.reset(SDL_CreateWindow(options.title.c_str(), options.width, options.height, SDL_WINDOW_RESIZABLE));
            check(window != nullptr, "SDL_CreateWindow");
            check(SDL_SetWindowMinimumSize(window.get(), options.minWidth, options.minHeight), "SDL_SetWindowMinimumSize");
        }
        windowId = SDL_GetWindowID(window.get());
        check(windowId != 0, "SDL_GetWindowID");
        scrubHoverCursor.reset(SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NS_RESIZE));
        scrollHoverCursor.reset(SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_MOVE));
        ewHoverCursor.reset(SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_EW_RESIZE));
        const char* driver = options.rendererDriver.empty() ? (embedded ? "direct3d11" : nullptr)
                                                           : options.rendererDriver.c_str();
        renderer.reset(SDL_CreateRenderer(window.get(), driver));
        check(renderer != nullptr, "SDL_CreateRenderer");
        if (options.vsync != 0) {
            SDL_SetRenderVSync(renderer.get(), options.vsync);
        }
        check(SDL_SetRenderDrawBlendMode(renderer.get(), SDL_BLENDMODE_BLEND), "SDL_SetRenderDrawBlendMode");
        initVulkanSync();
        refreshSize();
        resetRendererResources();
        if (!embedded) check(SDL_AddEventWatch(onExpose, this), "SDL_AddEventWatch");
#ifdef _WIN32
        if (embedded) {
            nativeEditor.attachInput(windowId);
            ShowWindow(nativeEditor.hwnd(), SW_SHOWNOACTIVATE);
        }
#endif
    }

    ~Impl()
    {
        releaseScrubCursor();
        restoreHoverCursor();
        if (embedded) {
#ifdef _WIN32
            nativeEditor.detachInput();
#endif
            if (textInputActive) SDL_StopTextInput(window.get());
        } else {
            SDL_RemoveEventWatch(onExpose, this);
        }
    }

    void restoreHoverCursor()
    {
        auto* current = SDL_GetCursor();
        if ((scrubHoverCursor && current == scrubHoverCursor.get()) ||
            (scrollHoverCursor && current == scrollHoverCursor.get()) ||
            (ewHoverCursor && current == ewHoverCursor.get())) {
            SDL_SetCursor(SDL_GetDefaultCursor());
        }
    }

    void syncHoverCursor()
    {
        const auto* node = findInteractive(focusables, hovered);
        const auto* field = node ? std::get_if<TextFieldData>(&node->content) : nullptr;
        const auto* viewport = node ? std::get_if<ViewportData>(&node->content) : nullptr;
        if (viewport && viewport->style.onPointer && viewport->style.horizontalCursor && ewHoverCursor) {
            if (SDL_GetCursor() != ewHoverCursor.get()) SDL_SetCursor(ewHoverCursor.get());
        } else if (viewport && (viewport->style.onScroll || viewport->style.onPointer) && scrollHoverCursor) {
            if (SDL_GetCursor() != scrollHoverCursor.get()) SDL_SetCursor(scrollHoverCursor.get());
        } else if (node && scrubHoverCursor &&
                   (std::holds_alternative<DialData>(node->content) || (field && field->integerRange))) {
            if (SDL_GetCursor() != scrubHoverCursor.get()) SDL_SetCursor(scrubHoverCursor.get());
        } else {
            restoreHoverCursor();
        }
    }

    void resetRendererResources()
    {
        focusables.clear();
        nodes.clear();
        icons.clear();
        bitmaps.clear();
        labels.clear();
        if (dialEditor) dialEditor->text.prepared.reset();
        textEngine.reset(TTF_CreateRendererTextEngine(renderer.get()));
        check(textEngine != nullptr, "TTF_CreateRendererTextEngine");
        contentDirty = true;
    }

    using FontKey = std::tuple<int, int, std::uintptr_t, std::size_t>;

    AssetView fontAssetFor(const TextStyle& style) const
    {
        if (style.fontAsset) return style.fontAsset;
        return style.monospaced && options.monoFontAsset ? options.monoFontAsset : options.fontAsset;
    }

    FontKey fontKey(const TextStyle& style) const
    {
        const auto asset = fontAssetFor(style);
        return {style.size, style.letterSpacing, reinterpret_cast<std::uintptr_t>(asset.data), asset.size};
    }

    TTF_Font* getFont(const TextStyle& style)
    {
        auto& typeface = fonts[fontKey(style)];
        if (!typeface.font) {
            Typeface loaded;
            const auto size = static_cast<float>(style.size);
            const auto asset = fontAssetFor(style);
            if (asset) {
                loaded.stream.reset(asset.openIO());
                check(loaded.stream != nullptr, "Open embedded font stream");
                loaded.font.reset(TTF_OpenFontIO(loaded.stream.get(), false, size));
                check(loaded.font != nullptr, "TTF_OpenFontIO");
            } else {
                loaded.font.reset(TTF_OpenFont(options.fontPath.c_str(), size));
                if (!loaded.font) {
                    throw std::runtime_error("Cannot open font " + options.fontPath + ": " + SDL_GetError());
                }
            }
            check(TTF_SetFontCharSpacing(loaded.font.get(), style.letterSpacing),
                  "TTF_SetFontCharSpacing");
            typeface = std::move(loaded);
        }
        return typeface.font.get();
    }

    void prepareLabel(Label& label)
    {
        if (label.style.size <= 0) throw std::invalid_argument("Text size must be positive.");
        if (label.value.empty()) return;

        const auto color = label.style.color;
        const auto shadeHash = detail::textStyleShadingHash(label.style);
        auto& cached = labels[{label.value, fontKey(label.style),
                               color.r, color.g, color.b, color.a, shadeHash}];
        if (auto prepared = cached.lock()) {
            label.prepared = std::move(prepared);
            return;
        }

        auto* font = getFont(label.style);
        auto prepared = std::make_shared<PreparedText>();
        if (shadeHash != 0) {
            const Resource<SDL_Surface, SDL_DestroySurface> raw(
                TTF_RenderText_Blended(font, label.value.data(), label.value.size(), {255, 255, 255, 255}));
            check(raw != nullptr, "TTF_RenderText_Blended");
            const Resource<SDL_Surface, SDL_DestroySurface> surf(
                SDL_ConvertSurface(raw.get(), SDL_PIXELFORMAT_RGBA32));
            check(surf != nullptr, "SDL_ConvertSurface (shaded text)");

            const int sw = surf->w;
            const int sh = surf->h;
            const auto& s = label.style;
            const float padGlow = s.glowColor.a != 0 ? std::ceil(s.glowRadius * 2.2f) : 0.0f;
            const float padShadow = s.shadow.a != 0
                ? std::ceil(s.shadowBlur * 2.2f + std::max(std::abs(s.shadowOffset.x), std::abs(s.shadowOffset.y)))
                : 0.0f;
            const float padStroke = s.strokeColor.a != 0 ? std::ceil(s.strokeWidth + 1.0f) : 0.0f;
            const int pad = std::max(2, static_cast<int>(std::max({padGlow, padShadow, padStroke})) + 1);
            const int w = sw + 2 * pad;
            const int h = sh + 2 * pad;

            std::vector<float> mask(static_cast<std::size_t>(w * h), 0.0f);
            int minY = h - 1;
            int maxY = 0;
            check(SDL_LockSurface(surf.get()), "SDL_LockSurface (shaded text)");
            for (int y = 0; y < sh; ++y) {
                const auto* rowPtr = static_cast<const Uint8*>(surf->pixels) + static_cast<std::size_t>(y) * surf->pitch;
                for (int x = 0; x < sw; ++x) {
                    const float a = rowPtr[x * 4 + 3] / 255.0f;
                    if (a > 0.02f) {
                        if (y + pad < minY) minY = y + pad;
                        if (y + pad > maxY) maxY = y + pad;
                    }
                    mask[static_cast<std::size_t>((y + pad) * w + (x + pad))] = a;
                }
            }
            SDL_UnlockSurface(surf.get());
            if (maxY <= minY) {
                minY = pad;
                maxY = pad + std::max(1, sh - 1);
            }

            std::vector<Uint8> rgba(static_cast<std::size_t>(w * h * 4), 0);

            // 1. Soft outer glow / LED bloom
            if (s.glowColor.a != 0 && s.glowRadius > 0.0f) {
                const auto glowField = detail::blurAlphaField(mask, w, h, s.glowRadius);
                const float gA = s.glowColor.a / 255.0f;
                for (int y = 0; y < h; ++y) {
                    for (int x = 0; x < w; ++x) {
                        const float v = std::min(1.0f, glowField[static_cast<std::size_t>(y * w + x)] * 1.45f);
                        if (v > 0.002f) detail::compositeOver(rgba, w, h, x, y, s.glowColor.r, s.glowColor.g, s.glowColor.b, v * gA);
                    }
                }
            }

            // 2. Drop shadow (offset + optional blur)
            if (s.shadow.a != 0) {
                const auto shadowField = s.shadowBlur > 0.0f ? detail::blurAlphaField(mask, w, h, s.shadowBlur) : mask;
                const int ox = static_cast<int>(std::lround(s.shadowOffset.x));
                const int oy = static_cast<int>(std::lround(s.shadowOffset.y));
                const float sA = s.shadow.a / 255.0f;
                for (int y = 0; y < h; ++y) {
                    const int sy = y - oy;
                    if (sy < 0 || sy >= h) continue;
                    for (int x = 0; x < w; ++x) {
                        const int sx = x - ox;
                        if (sx < 0 || sx >= w) continue;
                        const float v = shadowField[static_cast<std::size_t>(sy * w + sx)];
                        if (v > 0.002f) detail::compositeOver(rgba, w, h, x, y, s.shadow.r, s.shadow.g, s.shadow.b, v * sA);
                    }
                }
            }

            // 3. Outer stroke / outline
            if (s.strokeColor.a != 0 && s.strokeWidth > 0.0f) {
                const int rad = std::max(1, static_cast<int>(std::ceil(s.strokeWidth)));
                const float stA = s.strokeColor.a / 255.0f;
                for (int y = 0; y < h; ++y) {
                    for (int x = 0; x < w; ++x) {
                        float best = 0.0f;
                        for (int dy = -rad; dy <= rad; ++dy) {
                            const int ny = y + dy;
                            if (ny < 0 || ny >= h) continue;
                            for (int dx = -rad; dx <= rad; ++dx) {
                                const int nx = x + dx;
                                if (nx < 0 || nx >= w) continue;
                                const float dist = std::sqrt(static_cast<float>(dx * dx + dy * dy));
                                const float cov = std::clamp(s.strokeWidth + 0.55f - dist, 0.0f, 1.0f);
                                if (cov <= 0.0f) continue;
                                best = std::max(best, mask[static_cast<std::size_t>(ny * w + nx)] * cov);
                            }
                        }
                        if (best > 0.002f) detail::compositeOver(rgba, w, h, x, y, s.strokeColor.r, s.strokeColor.g, s.strokeColor.b, best * stA);
                    }
                }
            }

            // 4. Main glyph fill (solid, vertical gradient, or multi-band chrome metallic shader) + 3D inner bevel
            const bool hasGrad = s.gradientBottom.a != 0;
            const float spanY = static_cast<float>(std::max(1, maxY - minY));
            const float spanX = static_cast<float>(std::max(1, sw));
            const float fillA = s.color.a / 255.0f;
            const float bhA = s.bevelHighlight.a / 255.0f;
            const float bsA = s.bevelShadow.a / 255.0f;
            auto lerpC = [](float a, float b, float t) noexcept { return a + (b - a) * std::clamp(t, 0.0f, 1.0f); };
            for (int y = 0; y < h; ++y) {
                const float t = std::clamp((static_cast<float>(y) - static_cast<float>(minY)) / spanY, 0.0f, 1.0f);
                float baseR = hasGrad ? lerpC(s.color.r, s.gradientBottom.r, t) : static_cast<float>(s.color.r);
                float baseG = hasGrad ? lerpC(s.color.g, s.gradientBottom.g, t) : static_cast<float>(s.color.g);
                float baseB = hasGrad ? lerpC(s.color.b, s.gradientBottom.b, t) : static_cast<float>(s.color.b);
                if (s.metallic) {
                    // 5-stop liquid-chrome / machined steel horizon reflection curve:
                    // bright sky top -> white specular crest -> sharp dark steel horizon -> luminous lower bounce -> deep metallic base
                    const float topR = static_cast<float>(s.color.r), topG = static_cast<float>(s.color.g), topB = static_cast<float>(s.color.b);
                    const float botR = hasGrad ? static_cast<float>(s.gradientBottom.r) : topR * 0.55f;
                    const float botG = hasGrad ? static_cast<float>(s.gradientBottom.g) : topG * 0.55f;
                    const float botB = hasGrad ? static_cast<float>(s.gradientBottom.b) : topB * 0.62f;
                    const float darkR = botR * 0.24f, darkG = botG * 0.22f, darkB = botB * 0.30f;
                    const float crestR = std::min(255.0f, topR * 1.12f + 22.0f);
                    const float crestG = std::min(255.0f, topG * 1.12f + 22.0f);
                    const float crestB = std::min(255.0f, topB * 1.12f + 24.0f);
                    if (t < 0.34f) {
                        const float u = t / 0.34f;
                        baseR = lerpC(topR * 0.88f, crestR, u);
                        baseG = lerpC(topG * 0.88f, crestG, u);
                        baseB = lerpC(topB * 0.92f, crestB, u);
                    } else if (t < 0.48f) {
                        // Sharp chrome horizon dip
                        const float u = (t - 0.34f) / 0.14f;
                        const float sCurve = u * u * (3.0f - 2.0f * u);
                        baseR = lerpC(crestR, darkR, sCurve);
                        baseG = lerpC(crestG, darkG, sCurve);
                        baseB = lerpC(crestB, darkB, sCurve);
                    } else if (t < 0.76f) {
                        // Luminous brushed-metal lower reflection bounce
                        const float u = (t - 0.48f) / 0.28f;
                        const float bounce = std::sin(u * 3.14159265f * 0.65f);
                        baseR = lerpC(darkR, botR * 1.12f + 16.0f, bounce);
                        baseG = lerpC(darkG, botG * 1.12f + 16.0f, bounce);
                        baseB = lerpC(darkB, botB * 1.16f + 20.0f, bounce);
                    } else {
                        // Deep metallic base edge
                        const float u = (t - 0.76f) / 0.24f;
                        baseR = lerpC(botR * 1.05f, darkR * 1.45f, u);
                        baseG = lerpC(botG * 1.05f, darkG * 1.45f, u);
                        baseB = lerpC(botB * 1.08f, darkB * 1.55f, u);
                    }
                }
                for (int x = 0; x < w; ++x) {
                    const float m = mask[static_cast<std::size_t>(y * w + x)];
                    if (m <= 0.002f) continue;
                    float pr = baseR, pg = baseG, pb = baseB;
                    if (s.metallic) {
                        // Subtle diagonal anisotropic brushed-metal specular glints + micro grain
                        const float nx = static_cast<float>(x - pad) / spanX;
                        const float diag = std::sin((nx * 5.5f + t * 1.4f) * 3.14159265f);
                        const float glint = std::pow(std::max(0.0f, diag), 4.0f) * 34.0f;
                        const float brush = ((y & 1) == 0 ? 5.0f : -5.0f);
                        pr = std::clamp(pr + glint + brush, 0.0f, 255.0f);
                        pg = std::clamp(pg + glint + brush, 0.0f, 255.0f);
                        pb = std::clamp(pb + glint * 1.06f + brush, 0.0f, 255.0f);
                    }
                    const Uint8 fr = static_cast<Uint8>(std::lround(std::clamp(pr, 0.0f, 255.0f)));
                    const Uint8 fg = static_cast<Uint8>(std::lround(std::clamp(pg, 0.0f, 255.0f)));
                    const Uint8 fb = static_cast<Uint8>(std::lround(std::clamp(pb, 0.0f, 255.0f)));
                    detail::compositeOver(rgba, w, h, x, y, fr, fg, fb, m * fillA);
                    if (bhA > 0.0f && y > 0) {
                        const float up = mask[static_cast<std::size_t>((y - 1) * w + x)];
                        const float left = x > 0 ? mask[static_cast<std::size_t>(y * w + (x - 1))] : 0.0f;
                        const float edge = std::clamp(std::max(m - up, (m - left) * 0.55f), 0.0f, 1.0f);
                        if (edge > 0.02f) detail::compositeOver(rgba, w, h, x, y, s.bevelHighlight.r, s.bevelHighlight.g, s.bevelHighlight.b, edge * m * bhA);
                    }
                    if (bsA > 0.0f && y + 1 < h) {
                        const float dn = mask[static_cast<std::size_t>((y + 1) * w + x)];
                        const float right = x + 1 < w ? mask[static_cast<std::size_t>(y * w + (x + 1))] : 0.0f;
                        const float edge = std::clamp(std::max(m - dn, (m - right) * 0.55f), 0.0f, 1.0f);
                        if (edge > 0.02f) detail::compositeOver(rgba, w, h, x, y, s.bevelShadow.r, s.bevelShadow.g, s.bevelShadow.b, edge * m * bsA);
                    }
                }
            }

            prepared->shadedTexture.reset(
                SDL_CreateTexture(renderer.get(), SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, w, h));
            check(prepared->shadedTexture != nullptr, "SDL_CreateTexture (shaded text)");
            check(SDL_SetTextureBlendMode(prepared->shadedTexture.get(), SDL_BLENDMODE_BLEND), "SDL_SetTextureBlendMode (shaded text)");
            check(SDL_UpdateTexture(prepared->shadedTexture.get(), nullptr, rgba.data(), w * 4), "SDL_UpdateTexture (shaded text)");
            prepared->shadedOffset = {-static_cast<float>(pad), -static_cast<float>(pad)};
            prepared->shadedSize = {static_cast<float>(w), static_cast<float>(h)};
            prepared->size = {static_cast<float>(sw), static_cast<float>(sh)};
        } else {
            prepared->text.reset(TTF_CreateText(textEngine.get(), font,
                                                label.value.data(), label.value.size()));
            check(prepared->text != nullptr, "TTF_CreateText");
            check(TTF_SetTextColor(prepared->text.get(), color.r, color.g, color.b, color.a), "TTF_SetTextColor");
            int width = 0;
            int height = 0;
            check(TTF_GetTextSize(prepared->text.get(), &width, &height), "TTF_GetTextSize");
            prepared->size = {static_cast<float>(width), static_cast<float>(height)};
        }
        cached = prepared;
        label.prepared = std::move(prepared);
    }

    std::shared_ptr<const SvgTexture> rasterize(const SvgIcon& icon)
    {
        if (!icon.asset || icon.size <= 0) {
            throw std::invalid_argument("SVG icon requires an asset and a positive size.");
        }
        for (const auto& entry : icons) {
            if (entry.asset.data == icon.asset.data && entry.asset.size == icon.asset.size &&
                entry.size == icon.size) {
                if (auto raster = entry.raster.lock()) return raster;
            }
        }

        const Resource<SDL_IOStream, SDL_CloseIO> stream(icon.asset.openIO());
        check(stream != nullptr, "Open icon stream");
        const auto* bytes = static_cast<const unsigned char*>(icon.asset.data);
        const bool isPng = bytes != nullptr && icon.asset.size >= 4
            && bytes[0] == 0x89 && bytes[1] == 'P' && bytes[2] == 'N' && bytes[3] == 'G';
        const Resource<SDL_Surface, SDL_DestroySurface> surface(
            isPng ? IMG_Load_IO(stream.get(), false)
                  : IMG_LoadSizedSVG_IO(stream.get(), icon.size, icon.size));
        check(surface != nullptr, isPng ? "IMG_Load_IO (PNG icon)" : "IMG_LoadSizedSVG_IO");

        auto image = std::make_shared<SvgTexture>();
        image->texture.reset(SDL_CreateTextureFromSurface(renderer.get(), surface.get()));
        check(image->texture != nullptr, "SDL_CreateTextureFromSurface (icon)");
        check(SDL_SetTextureBlendMode(image->texture.get(), SDL_BLENDMODE_BLEND), "SDL_SetTextureBlendMode");
        if (isPng) {
            SDL_SetTextureScaleMode(image->texture.get(), SDL_SCALEMODE_LINEAR);
            image->size = {static_cast<float>(icon.size), static_cast<float>(icon.size)};
        } else {
            image->size = {static_cast<float>(surface->w), static_cast<float>(surface->h)};
        }
        icons.push_back({icon.asset, icon.size, image});
        return image;
    }

    std::shared_ptr<Bitmap> loadBitmap(const BitmapSource& source)
    {
        for (const auto& entry : bitmaps) {
            if (detail::sameSource(source, entry.source)) {
                if (auto bitmap = entry.bitmap.lock()) return bitmap;
            }
        }
        auto bitmap = std::make_shared<Bitmap>(source);
        bitmaps.push_back({source, bitmap});
        return bitmap;
    }

    void prepare(std::vector<Node>& children, std::vector<Node*>& interactiveNodes)
    {
        for (auto& child : children) {
            if (auto* label = std::get_if<Label>(&child.content)) {
                prepareLabel(*label);
                child.size = label->size();
            } else if (auto* icon = std::get_if<IconData>(&child.content)) {
                icon->raster = rasterize(icon->style);
                child.size = icon->raster->size;
            } else if (auto* image = std::get_if<BitmapData>(&child.content)) {
                if (!image->style.sizeForWindow && (image->style.width < 0 || image->style.height < 0)) {
                    throw std::invalid_argument("Image dimensions must be nonnegative.");
                }
                image->bitmap = loadBitmap(image->source);
                if (!image->style.sizeForWindow) {
                    child.size = detail::imageSize(image->bitmap->size(), {image->style.width, image->style.height});
                }
            } else if (auto* viewport = std::get_if<ViewportData>(&child.content)) {
                if (viewport->style.onScroll || viewport->style.onPointer) {
                    if (findInteractive(interactiveNodes, viewport->id))
                        throw std::invalid_argument("Duplicate interactive ID: " + viewport->id);
                    prepareLabel(viewport->hint);
                    interactiveNodes.push_back(&child);
                }
                if (!viewport->style.sizeForWindow) {
                    child.size = {static_cast<float>(viewport->style.width),
                                  static_cast<float>(viewport->style.height)};
                }
            } else if (auto* button = std::get_if<ButtonData>(&child.content)) {
                if (findInteractive(interactiveNodes, button->id)) {
                    throw std::invalid_argument("Duplicate interactive ID: " + button->id);
                }
                prepareLabel(button->label);
                if (button->style.leadingIcon.asset) button->icon = rasterize(button->style.leadingIcon);
                const auto contentSize = buttonContentSize(*button);
                child.size = {
                    std::max(static_cast<float>(button->style.minWidth),
                             contentSize.x + 2.0f * static_cast<float>(button->style.horizontalPadding)),
                    std::max(static_cast<float>(button->style.minHeight),
                             contentSize.y + 2.0f * static_cast<float>(button->style.verticalPadding)),
                };
                interactiveNodes.push_back(&child);
            } else if (auto* field = std::get_if<TextFieldData>(&child.content)) {
                if (findInteractive(interactiveNodes, field->id)) {
                    throw std::invalid_argument("Duplicate interactive ID: " + field->id);
                }
                field->font = getFont(field->style.text);
                field->lineHeight = static_cast<float>(TTF_GetFontHeight(field->font));
                prepareLabel(field->text);
                const int available = field->style.width - 2 * field->style.horizontalPadding;
                if (!field->integerRange && available > 0 && field->text.size().x > available) {
                    const std::string ellipsis = "\xe2\x80\xa6";
                    const int remaining = available - static_cast<int>(measurePrefix(field->font, ellipsis, ellipsis.size()));
                    if (remaining > 0) {
                        std::size_t bytes = 0;
                        check(TTF_MeasureString(field->font, field->text.value.data(), field->text.value.size(),
                                                remaining, nullptr, &bytes), "TTF_MeasureString (text field)");
                        field->clippedText = {field->text.value.substr(0, bytes) + ellipsis, field->text.style, {}};
                        prepareLabel(field->clippedText);
                    }
                }
                if (field->text.value.empty() && !field->placeholder.value.empty()) {
                    prepareLabel(field->placeholder);
                }
                const float contentHeight = std::max({field->lineHeight, field->text.size().y, field->placeholder.size().y});
                child.size = {
                    static_cast<float>(field->style.width),
                    field->style.height > 0 ? static_cast<float>(field->style.height)
                                           : contentHeight + 2.0f * field->style.verticalPadding,
                };
                interactiveNodes.push_back(&child);
            } else if (auto* area = std::get_if<TextAreaData>(&child.content)) {
                if (findInteractive(interactiveNodes, area->id)) {
                    throw std::invalid_argument("Duplicate interactive ID: " + area->id);
                }
                area->font = getFont(area->style.text);
                if (!area->style.sizeForWindow) {
                    child.size = {
                        static_cast<float>(area->style.width),
                        static_cast<float>(area->style.height),
                    };
                }
                interactiveNodes.push_back(&child);
            } else if (auto* slider = std::get_if<SliderData>(&child.content)) {
                if (findInteractive(interactiveNodes, slider->id)) {
                    throw std::invalid_argument("Duplicate interactive ID: " + slider->id);
                }
                child.size = {
                    static_cast<float>(slider->style.width),
                    static_cast<float>(slider->style.height),
                };
                interactiveNodes.push_back(&child);
            } else if (auto* dial = std::get_if<DialData>(&child.content)) {
                if (dial->style.knobTexture) dial->knobTexture = loadBitmap(dial->style.knobTexture);
                if (findInteractive(interactiveNodes, dial->id)) {
                    throw std::invalid_argument("Duplicate interactive ID: " + dial->id);
                }
                prepareLabel(dial->label);
                prepareLabel(dial->valueLabel);
                const auto d = static_cast<float>(dial->style.size);
                const bool hasText = !dial->label.value.empty() || !dial->valueLabel.value.empty();
                if (!hasText) {
                    child.size = {d, d};
                } else {
                    const float textColW = std::max(dial->label.size().x, dial->valueLabel.size().x);
                    const float spacing = dial->style.spacingScale;
                    const float autoW = d + textColW + 20.0f * spacing;
                    const float totalW = dial->style.cellWidth > 0
                        ? static_cast<float>(dial->style.cellWidth)
                        : autoW;
                    const float textColH = dial->label.size().y + dial->valueLabel.size().y + 5.0f * spacing;
                    const float totalH = std::max({d + 6.0f * spacing, textColH, static_cast<float>(dial->style.cellHeight)});
                    child.size = {SDL_ceilf(totalW), SDL_ceilf(totalH)};
                }
                interactiveNodes.push_back(&child);
            } else if (auto* seg = std::get_if<SegmentedControlData>(&child.content)) {
                if (findInteractive(interactiveNodes, seg->id)) {
                    throw std::invalid_argument("Duplicate interactive ID: " + seg->id);
                }
                float maxW = static_cast<float>(seg->style.minSegmentWidth);
                float maxH = 0.0f;
                for (auto& segmentLabel : seg->segments) {
                    prepareLabel(segmentLabel);
                    maxW = std::max(maxW, segmentLabel.size().x + 2.0f * static_cast<float>(seg->style.horizontalPadding));
                    maxH = std::max(maxH, segmentLabel.size().y);
                }
                seg->segmentWidth = SDL_ceilf(maxW);
                const float segHeight = SDL_ceilf(maxH + 2.0f * static_cast<float>(seg->style.verticalPadding));
                const float pad = static_cast<float>(seg->style.padding);
                child.size = {
                    seg->segmentWidth * static_cast<float>(seg->segments.size()) + 2.0f * pad,
                    segHeight + 2.0f * pad,
                };
                interactiveNodes.push_back(&child);
            } else if (auto* dlg = std::get_if<DialogData>(&child.content)) {
                child.size = {0.0f, 0.0f};
                std::vector<Node*> dialogFocusables;
                prepare(dlg->children, dialogFocusables);
                activeDialog = dlg;
                activeDialogFocusables = std::move(dialogFocusables);
            } else {
                auto& layout = std::get<LinearLayoutData>(child.content);
                if (layout.style.surface.backgroundTexture) {
                    layout.surfaceTexture = loadBitmap(layout.style.surface.backgroundTexture);
                }
                prepare(layout.children, interactiveNodes);
            }
        }
    }

    void recompose()
    {
        std::vector<Node> next;
        std::vector<detail::Dependency> reads;
        if (content) {
            const detail::ReadScope readScope(reads);
            detail::CompositionAccess::build(content, next, options.colorScheme);
        }

        icons.erase(std::remove_if(icons.begin(), icons.end(), [](const auto& icon) {
            return icon.raster.expired();
        }), icons.end());
        bitmaps.erase(std::remove_if(bitmaps.begin(), bitmaps.end(), [](const auto& bitmap) {
            return bitmap.bitmap.expired();
        }), bitmaps.end());
        for (auto it = labels.begin(); it != labels.end();) {
            if (it->second.expired()) it = labels.erase(it);
            else ++it;
        }
        std::vector<Node*> nextFocusables;
        activeDialog = nullptr;
        activeDialogFocusables.clear();
        prepare(next, nextFocusables);
        nodes.swap(next);
        if (activeDialog) {
            focusables.swap(activeDialogFocusables);
        } else {
            focusables.swap(nextFocusables);
        }
        dependencies.swap(reads);

        if (!findInteractive(focusables, focused)) focused.clear();
        if (dialEditor) {
            const auto* node = findInteractive(focusables, dialEditor->id);
            if (!node || !std::holds_alternative<DialData>(node->content)) dialEditor.reset();
        }
        if (!pointerPressed.empty() && !findInteractive(focusables, pointerPressed)) {
            releaseScrubCursor();
            pointerPressed.clear();
            pointerButton = 0;
        }
        if (!findInteractive(focusables, hovered)) hovered.clear();
        syncHoverCursor();
        for (auto it = textEdits.begin(); it != textEdits.end();) {
            const auto* node = findInteractive(focusables, it->first);
            if (dialEditor && dialEditor->id == it->first) {
                ++it;
            } else if (!node || !std::holds_alternative<TextFieldData>(node->content)) {
                it = textEdits.erase(it);
            } else {
                const auto& value = std::get<TextFieldData>(node->content).text.value;
                it->second.caret = clampUtf8(value, it->second.caret);
                it->second.anchor = clampUtf8(value, it->second.anchor);
                ++it;
            }
        }
        syncTextInput();
        contentDirty = false;
        layoutDirty = true;
        redraw = true;
    }

    void layoutDialogs(std::vector<Node>& list, WindowSize windowSize)
    {
        for (auto& child : list) {
            if (auto* dlg = std::get_if<DialogData>(&child.content)) {
                const LinearLayoutStyle bodyStyle{dlg->style.spacing, dlg->style.padding, Alignment::Center};
                const auto contentSize = linearSize(dlg->children, Orientation::Vertical, bodyStyle);
                const float cardW = std::min(static_cast<float>(std::max(1, windowSize.width - 16)),
                                             std::max(static_cast<float>(dlg->style.width), contentSize.x));
                const float cardH = std::min(static_cast<float>(std::max(1, windowSize.height - 16)),
                                             contentSize.y);
                const float cx = align(dlg->style.horizontalAlignment, static_cast<float>(windowSize.width), cardW);
                const float cy = align(dlg->style.verticalAlignment, static_cast<float>(windowSize.height), cardH);
                child.bounds = {0.0f, 0.0f, static_cast<float>(windowSize.width), static_cast<float>(windowSize.height)};
                dlg->cardBounds = {SDL_floorf(cx), SDL_floorf(cy), SDL_ceilf(cardW), SDL_ceilf(cardH)};
                placeLinear(dlg->children, Orientation::Vertical, bodyStyle, dlg->cardBounds);
            } else if (auto* layout = std::get_if<LinearLayoutData>(&child.content)) {
                layoutDialogs(layout->children, windowSize);
            }
        }
    }

    void layout(WindowSize windowSize)
    {
        const LinearLayoutStyle root;
        measureWindowImages(nodes, windowSize);
        const auto size = linearSize(nodes, Orientation::Vertical, root);
        const float x = align(options.horizontalAlignment, static_cast<float>(windowSize.width), size.x);
        const float y = align(options.verticalAlignment, static_cast<float>(windowSize.height), size.y);
        placeLinear(nodes, Orientation::Vertical, root, {x, y, size.x, size.y});
        layoutDialogs(nodes, windowSize);
    }

    void color(SDL_Color value)
    {
        check(SDL_SetRenderDrawColor(renderer.get(), value.r, value.g, value.b, value.a),
              "SDL_SetRenderDrawColor");
    }

    void drawLabel(const Label& label, SDL_FRect bounds)
    {
        if (!label.prepared) return;
        const auto size = label.prepared->size;
        const float x = SDL_floorf(bounds.x + align(Alignment::Center, bounds.w, size.x));
        const float y = SDL_floorf(bounds.y + align(Alignment::Center, bounds.h, size.y));
        if (label.prepared->shadedTexture) {
            const SDL_FRect dst{
                x + label.prepared->shadedOffset.x,
                y + label.prepared->shadedOffset.y,
                label.prepared->shadedSize.x,
                label.prepared->shadedSize.y,
            };
            check(SDL_RenderTexture(renderer.get(), label.prepared->shadedTexture.get(), nullptr, &dst),
                  "SDL_RenderTexture (shaded text)");
            return;
        }
        auto* text = label.prepared->text.get();
        if (label.style.shadow.a != 0) {
            check(TTF_SetTextColor(text, label.style.shadow.r, label.style.shadow.g,
                                   label.style.shadow.b, label.style.shadow.a), "TTF_SetTextColor (shadow)");
            check(TTF_DrawRendererText(text, x + label.style.shadowOffset.x, y + label.style.shadowOffset.y),
                  "TTF_DrawRendererText (shadow)");
            check(TTF_SetTextColor(text, label.style.color.r, label.style.color.g,
                                   label.style.color.b, label.style.color.a), "TTF_SetTextColor (restore)");
        }
        // Snap only the final glyph position so nested centers keep their half pixels.
        check(TTF_DrawRendererText(text, x, y), "TTF_DrawRendererText");
    }

    void drawIcon(const SvgTexture& image, SDL_Color tint, SDL_FRect bounds)
    {
        auto* texture = image.texture.get();
        check(SDL_SetTextureColorMod(texture, tint.r, tint.g, tint.b), "SDL_SetTextureColorMod");
        check(SDL_SetTextureAlphaMod(texture, tint.a), "SDL_SetTextureAlphaMod");
        const auto destination = pixelBounds({
            bounds.x + align(Alignment::Center, bounds.w, image.size.x),
            bounds.y + align(Alignment::Center, bounds.h, image.size.y),
            image.size.x, image.size.y,
        });
        check(SDL_RenderTexture(renderer.get(), texture, nullptr, &destination), "SDL_RenderTexture (SVG icon)");
    }

    void drawBitmap(const BitmapData& image, SDL_FRect bounds)
    {
        bounds = pixelBounds(bounds);
        if (image.style.background.a != 0) {
            color(image.style.background);
            check(SDL_RenderFillRect(renderer.get(), &bounds), "SDL_RenderFillRect (image background)");
        }
        const auto placement = detail::placeImage(image.bitmap->size(), bounds, image.style);
        if (image.bitmap->draw(renderer.get(), placement, image.style.sampling, deferBitmapBuilds)) {
            needsBitmapRefine = true;
        }
    }

    void drawViewport(const ViewportData& viewport, SDL_FRect rawBounds)
    {
        const auto bounds = pixelBounds(rawBounds);
        if (viewport.style.background.a != 0) {
            color(viewport.style.background);
            check(SDL_RenderFillRect(renderer.get(), &bounds), "SDL_RenderFillRect (viewport background)");
        }
        if (bounds.w > 0 && bounds.h > 0) {
            const auto canvas = viewport.style.canvasSizeForWindow
                ? viewport.style.canvasSizeForWindow(drawableSize.get())
                : WindowSize{static_cast<int>(bounds.w), static_cast<int>(bounds.h)};
            if (canvas.width > 0 && canvas.height > 0) {
                if (SDL_Texture* tex = viewport.render(renderer.get(), canvas)) {
                    ImageStyle placementStyle;
                    placementStyle.contentScale = viewport.style.contentScale;
                    if (placementStyle.contentScale == ContentScale::None) {
                        // Keep both the source and destination on whole pixels in 1:1 mode.
                        placementStyle.horizontalAlignment = Alignment::Start;
                        placementStyle.verticalAlignment = Alignment::Start;
                    }
                    const SDL_FPoint natural{static_cast<float>(canvas.width), static_cast<float>(canvas.height)};
                    const auto placement = detail::placeImage(natural, bounds, placementStyle);
                    float textureWidth = 0.0f;
                    float textureHeight = 0.0f;
                    check(SDL_GetTextureSize(tex, &textureWidth, &textureHeight), "SDL_GetTextureSize (viewport)");
                    const float scaleX = textureWidth / natural.x;
                    const float scaleY = textureHeight / natural.y;
                    const auto& src = placement.source;
                    const SDL_FRect source{src.x * scaleX, src.y * scaleY, src.w * scaleX, src.h * scaleY};
                    check(SDL_RenderTexture(renderer.get(), tex, &source, &placement.destination),
                          "SDL_RenderTexture (viewport)");
                }
            }
        }
        if (viewport.style.onScroll && hovered == viewport.id && viewport.hint.prepared) {
            const auto size = viewport.hint.size();
            const float bar = std::max(1.0f, std::round(size.y / 7.0f));
            const SDL_FRect caption{bounds.x, bounds.y + bounds.h - size.y - bar, bounds.w, size.y};
            color({31, 21, 37, 235});
            SDL_RenderFillRect(renderer.get(), &caption);
            drawLabel(viewport.hint, caption);
            const auto position = viewport.style.scrollPosition;
            const SDL_FRect horizontal{bounds.x + position.x * bounds.w * 0.8f,
                bounds.y + bounds.h - bar, bounds.w * 0.2f, bar};
            const SDL_FRect vertical{bounds.x + bounds.w - bar,
                bounds.y + (1.0f - position.y) * bounds.h * 0.8f, bar, bounds.h * 0.2f};
            color(viewport.hint.style.color);
            SDL_RenderFillRect(renderer.get(), &horizontal);
            SDL_RenderFillRect(renderer.get(), &vertical);
        }
        if (viewport.style.border.a != 0) {
            color(viewport.style.border);
            check(SDL_RenderRect(renderer.get(), &bounds), "SDL_RenderRect (viewport border)");
        }
    }

    void drawButtonContent(const ButtonData& button, SDL_FRect bounds)
    {
        const auto size = buttonContentSize(button);
        float left = bounds.x + align(Alignment::Center, bounds.w, size.x);
        if (button.icon) {
            drawIcon(*button.icon, button.style.leadingIcon.tint,
                     {left, bounds.y, button.icon->size.x, bounds.h});
            left += button.icon->size.x + buttonIconSpacing(button);
        }
        drawLabel(button.label, {left, bounds.y, button.label.size().x, bounds.h});
    }

    void drawInputLine(float x, float y, float width, SDL_Color tint, bool active)
    {
        if (width <= 0.0f || tint.a == 0) return;
        color(tint);
        const SDL_FRect line{SDL_floorf(x), SDL_floorf(y), width, active ? 2.0f : 1.0f};
        check(SDL_RenderFillRect(renderer.get(), &line), "SDL_RenderFillRect (input underline)");
    }

    void drawScrubHint(float left, float centerY, float availableWidth, SDL_Color tint)
    {
        if (availableWidth < 10.0f || tint.a == 0) return;
        const float x = SDL_floorf(left);
        const float y = SDL_floorf(centerY - 7.0f);
        const SDL_FPoint outline[] = {
            {x + 3, y}, {x + 6, y}, {x + 9, y + 3}, {x + 9, y + 10},
            {x + 6, y + 13}, {x + 3, y + 13}, {x, y + 10}, {x, y + 3}, {x + 3, y},
        };
        const SDL_FRect wheel{x + 4.0f, y + 3.0f, 2.0f, 4.0f};
        color(tint);
        check(SDL_RenderLines(renderer.get(), outline, SDL_arraysize(outline)), "SDL_RenderLines (scrub hint)");
        check(SDL_RenderFillRect(renderer.get(), &wheel), "SDL_RenderFillRect (scrub hint wheel)");
    }

    void drawTextField(const TextFieldData& field, SDL_FRect rawBounds)
    {
        const auto bounds = pixelBounds(rawBounds);
        const bool isScrubbing = scrubCursorHidden && field.id == pointerPressed;
        const bool isFocused = field.id == focused && !isScrubbing;
        const bool isHovered = field.id == hovered;
        const auto fill = isHovered && !isFocused && !field.integerRange ? field.style.hovered : field.style.background;
        if (fill.a != 0) {
            color(fill);
            check(SDL_RenderFillRect(renderer.get(), &bounds), "SDL_RenderFillRect (text field)");
        }

        const float padX = static_cast<float>(field.style.horizontalPadding);
        const float padY = static_cast<float>(field.style.verticalPadding);
        const float innerX = bounds.x + padX;
        const float innerY = bounds.y + padY;
        const float innerW = std::max(0.0f, bounds.w - 2.0f * padX);
        const float innerH = std::max(0.0f, bounds.h - 2.0f * padY);

        auto& edit = textEdits[field.id];
        edit.caret = clampUtf8(field.text.value, edit.caret);
        edit.anchor = clampUtf8(field.text.value, edit.anchor);

        const float caretX = measurePrefix(field.font, field.text.value, edit.caret);
        const float totalWidth = field.text.size().x;
        if (isFocused && innerW > 0.0f) {
            if (caretX - edit.scrollX > innerW - 2.0f) {
                edit.scrollX = caretX - (innerW - 2.0f);
            } else if (caretX - edit.scrollX < 0.0f) {
                edit.scrollX = caretX;
            }
            const float maxScroll = std::max(0.0f, totalWidth - innerW + 2.0f);
            edit.scrollX = std::clamp(edit.scrollX, 0.0f, maxScroll);
        } else {
            edit.scrollX = 0.0f;
        }

        const SDL_Rect clip{
            static_cast<int>(SDL_floorf(innerX)),
            static_cast<int>(SDL_floorf(innerY)),
            std::max(0, static_cast<int>(SDL_ceilf(innerW))),
            std::max(0, static_cast<int>(SDL_ceilf(innerH))),
        };
        const bool active = isFocused || isScrubbing;
        const auto lineColor = (active || isHovered) ? field.style.focus : field.style.border;
        const float textHeight = field.text.prepared ? field.text.size().y : field.placeholder.size().y;
        const float lineY = field.integerRange
            ? std::min(bounds.y + bounds.h - 2.0f, innerY + (innerH + textHeight) * 0.5f)
            : bounds.y + bounds.h - 2.0f;
        const float lineWidth = field.integerRange
            ? std::min(innerW, std::max({12.0f, totalWidth, field.placeholder.size().x}))
            : bounds.w;
        drawInputLine(field.integerRange ? innerX : bounds.x, lineY, lineWidth, lineColor, active);
        check(SDL_SetRenderClipRect(renderer.get(), &clip), "SDL_SetRenderClipRect (text field)");

        if (isFocused && edit.caret != edit.anchor) {
            const std::size_t selStart = std::min(edit.caret, edit.anchor);
            const std::size_t selEnd = std::max(edit.caret, edit.anchor);
            const float x1 = innerX + measurePrefix(field.font, field.text.value, selStart) - edit.scrollX;
            const float x2 = innerX + measurePrefix(field.font, field.text.value, selEnd) - edit.scrollX;
            const SDL_FRect selRect{x1, innerY, std::max(0.0f, x2 - x1), innerH};
            color(field.style.selection);
            check(SDL_RenderFillRect(renderer.get(), &selRect), "SDL_RenderFillRect (text selection)");
        }

        const auto& displayText = !isFocused && field.clippedText.prepared ? field.clippedText : field.text;
        if (displayText.prepared) {
            const float textY = innerY + align(Alignment::Center, innerH, displayText.size().y);
            check(TTF_DrawRendererText(displayText.prepared->text.get(),
                                       SDL_floorf(innerX - edit.scrollX), SDL_floorf(textY)),
                  "TTF_DrawRendererText (text field)");
        } else if (field.placeholder.prepared) {
            const float textY = innerY + align(Alignment::Center, innerH, field.placeholder.prepared->size.y);
            check(TTF_DrawRendererText(field.placeholder.prepared->text.get(),
                                       SDL_floorf(innerX), SDL_floorf(textY)),
                  "TTF_DrawRendererText (placeholder)");
        }

        if (isFocused) {
            const float drawCaretX = SDL_floorf(innerX + caretX - edit.scrollX);
            const SDL_FRect cursorRect{drawCaretX, innerY + 1.0f, 2.0f, std::max(1.0f, innerH - 2.0f)};
            color(field.style.cursor);
            check(SDL_RenderFillRect(renderer.get(), &cursorRect), "SDL_RenderFillRect (cursor)");
        }

        check(SDL_SetRenderClipRect(renderer.get(), nullptr), "SDL_SetRenderClipRect (reset)");
        if (field.integerRange && isHovered && !scrubCursorHidden && bounds.h >= 14.0f) {
            const float hintOffset = lineWidth + 7.0f;
            drawScrubHint(innerX + hintOffset, bounds.y + bounds.h * 0.5f,
                          innerW - hintOffset, field.style.focus);
        }
    }

    void drawTextArea(const TextAreaData& areaConst, SDL_FRect rawBounds)
    {
        auto& area = const_cast<TextAreaData&>(areaConst);
        const auto bounds = pixelBounds(rawBounds);
        const bool isFocused = area.id == focused;

        if (area.style.background.a != 0) {
            color(area.style.background);
            check(SDL_RenderFillRect(renderer.get(), &bounds), "SDL_RenderFillRect (text area)");
        }
        const auto borderColor = isFocused ? area.style.focus : area.style.border;
        if (borderColor.a != 0) {
            color(borderColor);
            check(SDL_RenderRect(renderer.get(), &bounds), "SDL_RenderRect (text area)");
        }

        const float padX = static_cast<float>(area.style.horizontalPadding);
        const float padY = static_cast<float>(area.style.verticalPadding);
        const float innerX = bounds.x + padX;
        const float innerY = bounds.y + padY;
        const float scrollbarReserve = 8.0f;
        const float innerW = std::max(1.0f, bounds.w - 2.0f * padX - scrollbarReserve);
        const float innerH = std::max(1.0f, bounds.h - 2.0f * padY);

        const std::string& displayStr = area.value.empty() ? area.style.placeholderText : area.value;
        const auto displayColor = area.value.empty() ? area.style.placeholder.color : area.style.text.color;
        const int wrapWidth = std::max(1, static_cast<int>(SDL_floorf(innerW)));

        if (!displayStr.empty() && (!area.prepared || area.preparedWrapWidth != wrapWidth)) {
            area.prepared.reset(TTF_CreateText(textEngine.get(), area.font, displayStr.data(), displayStr.size()));
            check(area.prepared != nullptr, "TTF_CreateText (text area)");
            check(TTF_SetTextColor(area.prepared.get(), displayColor.r, displayColor.g, displayColor.b, displayColor.a),
                  "TTF_SetTextColor (text area)");
            check(TTF_SetTextWrapWidth(area.prepared.get(), wrapWidth), "TTF_SetTextWrapWidth (text area)");
            int tw = 0;
            int th = 0;
            check(TTF_GetTextSize(area.prepared.get(), &tw, &th), "TTF_GetTextSize (text area)");
            area.contentSize = {static_cast<float>(tw), static_cast<float>(th)};
            area.preparedWrapWidth = wrapWidth;
        }

        auto& scrollY = textAreaScrollY[area.id];
        const float maxScroll = std::max(0.0f, area.contentSize.y - innerH);
        scrollY = std::clamp(scrollY, 0.0f, maxScroll);

        const SDL_Rect clip{
            static_cast<int>(SDL_floorf(innerX)),
            static_cast<int>(SDL_floorf(innerY)),
            std::max(0, static_cast<int>(SDL_ceilf(innerW))),
            std::max(0, static_cast<int>(SDL_ceilf(innerH))),
        };
        check(SDL_SetRenderClipRect(renderer.get(), &clip), "SDL_SetRenderClipRect (text area)");
        if (area.prepared) {
            check(TTF_DrawRendererText(area.prepared.get(), SDL_floorf(innerX), SDL_floorf(innerY - scrollY)),
                  "TTF_DrawRendererText (text area)");
        }
        check(SDL_SetRenderClipRect(renderer.get(), nullptr), "SDL_SetRenderClipRect (text area reset)");

        // Draw subtle vertical scrollbar when content overflows
        if (maxScroll > 1.0f && area.contentSize.y > 0.0f) {
            const float barW = 4.0f;
            const float barX = bounds.x + bounds.w - padX * 0.5f - barW;
            const SDL_FRect trackRect{barX, innerY, barW, innerH};
            if (area.style.scrollbarTrack.a != 0) {
                color(area.style.scrollbarTrack);
                check(SDL_RenderFillRect(renderer.get(), &trackRect), "SDL_RenderFillRect (textarea track)");
            }
            const float thumbH = std::max(16.0f, innerH * (innerH / area.contentSize.y));
            const float thumbY = innerY + (scrollY / maxScroll) * (innerH - thumbH);
            const SDL_FRect thumbRect{barX, thumbY, barW, thumbH};
            if (area.style.scrollbarThumb.a != 0) {
                color(area.style.scrollbarThumb);
                check(SDL_RenderFillRect(renderer.get(), &thumbRect), "SDL_RenderFillRect (textarea thumb)");
            }
        }
    }

    void drawSlider(const SliderData& slider, SDL_FRect rawBounds)
    {
        const auto bounds = pixelBounds(rawBounds);
        const bool isFocused = slider.id == focused;
        const bool isPressed = slider.id == pointerPressed;
        const bool isHovered = slider.id == hovered;

        if (isFocused) {
            const SDL_FRect border{bounds.x - 3.0f, bounds.y - 3.0f, bounds.w + 6.0f, bounds.h + 6.0f};
            color(slider.style.focus);
            check(SDL_RenderRect(renderer.get(), &border), "SDL_RenderRect (slider focus)");
        }

        const float radius = static_cast<float>(slider.style.thumbRadius);
        const float trackH = static_cast<float>(slider.style.trackHeight);
        const float trackLeft = bounds.x + radius;
        const float trackWidth = std::max(1.0f, bounds.w - 2.0f * radius);
        const float centerY = bounds.y + bounds.h * 0.5f;
        const float trackTop = SDL_floorf(centerY - trackH * 0.5f);

        const float clamped = std::clamp(slider.value, slider.minValue, slider.maxValue);
        const float t = (clamped - slider.minValue) / (slider.maxValue - slider.minValue);
        const float thumbX = trackLeft + t * trackWidth;

        const SDL_FRect trackRect{trackLeft, trackTop, trackWidth, trackH};
        color(slider.style.track);
        check(SDL_RenderFillRect(renderer.get(), &trackRect), "SDL_RenderFillRect (slider track)");

        const SDL_FRect activeRect{trackLeft, trackTop, std::max(0.0f, thumbX - trackLeft), trackH};
        if (activeRect.w > 0.0f) {
            color(slider.style.activeTrack);
            check(SDL_RenderFillRect(renderer.get(), &activeRect), "SDL_RenderFillRect (slider active)");
        }

        auto thumbColor = slider.style.thumb;
        if (isPressed) thumbColor = slider.style.thumbPressed;
        else if (isHovered) thumbColor = slider.style.thumbHovered;
        drawFilledCircle(renderer.get(), thumbX, centerY, radius, thumbColor);
    }

    void drawGroundedKnobShadow(float cx, float cy, float radius, Uint8 opacity)
    {
        const int key = std::max(8, static_cast<int>(std::lround(radius * 2.0f)));
        auto& entry = dialShadows[key];
        const float r = key * 0.5f;
        const float prop = std::clamp(std::pow(r / 14.0f, 0.65f), 0.65f, 1.55f);
        const float contactOx = 1.5f * prop;
        const float contactOy = 3.0f * prop;
        const float contactBlur = 1.8f * prop;
        const float ambOx = 2.4f * prop;
        const float ambOy = 4.6f * prop;
        const float ambBlur = 4.2f * prop;
        const int pad = static_cast<int>(std::ceil(ambBlur * 2.2f + std::max(ambOx, ambOy))) + 2;
        const int texSize = key + 2 * pad;

        if (!entry.texture) {
            const float center = texSize * 0.5f;
            std::vector<float> contactMask(static_cast<std::size_t>(texSize * texSize), 0.0f);
            std::vector<float> ambMask(static_cast<std::size_t>(texSize * texSize), 0.0f);
            for (int y = 0; y < texSize; ++y) {
                for (int x = 0; x < texSize; ++x) {
                    const float cd = std::hypot(x - (center + contactOx), y - (center + contactOy));
                    contactMask[static_cast<std::size_t>(y * texSize + x)] = std::clamp(r + 0.5f - cd, 0.0f, 1.0f);
                    const float ad = std::hypot(x - (center + ambOx), y - (center + ambOy));
                    ambMask[static_cast<std::size_t>(y * texSize + x)] = std::clamp(r * 1.02f + 0.5f - ad, 0.0f, 1.0f);
                }
            }
            const auto contactField = detail::blurAlphaField(contactMask, texSize, texSize, contactBlur);
            const auto ambField = detail::blurAlphaField(ambMask, texSize, texSize, ambBlur);
            std::vector<Uint8> rgba(static_cast<std::size_t>(texSize * texSize * 4), 0);
            for (int i = 0; i < texSize * texSize; ++i) {
                // Subtle natural contact (30%) + soft ambient (13%) shadow
                const float aAmb = ambField[static_cast<std::size_t>(i)] * 0.13f;
                const float aCon = contactField[static_cast<std::size_t>(i)] * 0.30f;
                const float outA = std::clamp(aCon + aAmb * (1.0f - aCon), 0.0f, 1.0f);
                rgba[static_cast<std::size_t>(i * 4 + 0)] = 10;
                rgba[static_cast<std::size_t>(i * 4 + 1)] = 14;
                rgba[static_cast<std::size_t>(i * 4 + 2)] = 18;
                rgba[static_cast<std::size_t>(i * 4 + 3)] = static_cast<Uint8>(std::lround(outA * 255.0f));
            }
            entry.texture.reset(SDL_CreateTexture(renderer.get(), SDL_PIXELFORMAT_RGBA32,
                                                  SDL_TEXTUREACCESS_STATIC, texSize, texSize));
            check(entry.texture != nullptr, "SDL_CreateTexture (dial shadow)");
            check(SDL_SetTextureBlendMode(entry.texture.get(), SDL_BLENDMODE_BLEND), "SDL_SetTextureBlendMode (dial shadow)");
            check(SDL_UpdateTexture(entry.texture.get(), nullptr, rgba.data(), texSize * 4), "SDL_UpdateTexture (dial shadow)");
            entry.size = {static_cast<float>(texSize), static_cast<float>(texSize)};
        }

        check(SDL_SetTextureAlphaMod(entry.texture.get(), opacity), "SDL_SetTextureAlphaMod (dial shadow)");
        const SDL_FRect dst{cx - entry.size.x * 0.5f, cy - entry.size.y * 0.5f, entry.size.x, entry.size.y};
        check(SDL_RenderTexture(renderer.get(), entry.texture.get(), nullptr, &dst), "SDL_RenderTexture (dial shadow)");
    }

    void drawDial(const DialData& dial, SDL_FRect rawBounds)
    {
        const auto bounds = pixelBounds(rawBounds);
        const bool isFocused = dial.id == focused;
        const bool isPressed = dial.id == pointerPressed;
        const bool isHovered = dial.id == hovered;
        const bool hasText = !dial.label.value.empty() || !dial.valueLabel.value.empty();

        if (hasText && dial.style.cardBackground.a != 0) {
            color(dial.style.cardBackground);
            check(SDL_RenderFillRect(renderer.get(), &bounds), "SDL_RenderFillRect (dial)");
        }

        const float spacing = dial.style.spacingScale;
        const float pad = hasText ? std::round(kDialTextPadding * spacing) : 0.0f;
        const float d = static_cast<float>(dial.style.size);
        const float cx = hasText ? (bounds.x + pad + d * 0.5f) : (bounds.x + bounds.w * 0.5f);
        const float cy = bounds.y + bounds.h * 0.5f;
        const float outerR = d * 0.5f;
        const float arcW = static_cast<float>(dial.style.arcThickness);
        const float trackOuter = outerR - 1.5f;
        const float trackInner = std::max(2.0f, trackOuter - arcW);

        constexpr float pi = 3.14159265359f;
        constexpr float startRad = 0.75f * pi; // 135 deg (bottom-left)
        constexpr float sweepRad = 1.50f * pi; // 270 deg clockwise to 405 deg (bottom-right)
        constexpr float endRad = startRad + sweepRad;

        if (dial.style.enumCount < 2 && dial.style.track.a != 0)
            drawArc(renderer.get(), cx, cy, trackInner, trackOuter, startRad, endRad, dial.style.track, false);

        // Crisp radial tick marks around the 270-degree sweep
        if (dial.style.tickCount >= 2 && dial.style.tickColor.a != 0) {
            const int nTicks = dial.style.tickCount;
            const float baseLen = dial.style.tickLength > 0.0f ? dial.style.tickLength : std::max(2.5f, d * 0.09f);
            const float tickInner = outerR - baseLen * 0.35f;
            const float tickW = std::max(1.0f, 1.05f * spacing);
            for (int i = 0; i < nTicks; ++i) {
                const float frac = static_cast<float>(i) / static_cast<float>(nTicks - 1);
                const float angle = startRad + frac * sweepRad;
                const bool major = (i == 0 || i == nTicks - 1 || i == (nTicks - 1) / 2 || (nTicks >= 20 && i % 4 == 0));
                const float len = major ? baseLen * 1.25f : baseLen * 0.82f;
                const float r0 = tickInner;
                const float r1 = tickInner + len;
                const float cs = std::cos(angle);
                const float sn = std::sin(angle);
                SDL_Color tc = dial.style.tickColor;
                if (!major) tc.a = static_cast<Uint8>(tc.a * 0.72f);
                drawThickLine(renderer.get(), cx + cs * r0, cy + sn * r0,
                              cx + cs * r1, cy + sn * r1, major ? tickW * 1.15f : tickW * 0.85f, tc);
            }
        }

        // Active value arc (unipolar or bipolar from 12 o'clock)
        const float clamped = std::clamp(dial.value, dial.minValue, dial.maxValue);
        const float t = (clamped - dial.minValue) / (dial.maxValue - dial.minValue);
        const float valueRad = startRad + t * sweepRad;
        const auto activeColor = isPressed ? detail::lighten(dial.style.activeTrack, 0.14f) : dial.style.activeTrack;
        if (dial.style.enumCount >= 2) {
            const int last = dial.style.enumCount - 1;
            const int selected = static_cast<int>(std::round(t * last));
            const float radius = (trackInner + trackOuter) * 0.5f;
            for (int i = 0; i <= last; ++i) {
                const float angle = startRad + sweepRad * i / last;
                drawFilledCircle(renderer.get(), cx + radius * std::cos(angle), cy + radius * std::sin(angle),
                                 arcW * 0.5f, i == selected ? activeColor : dial.style.track);
            }
        } else if (activeColor.a != 0 && dial.style.bipolar) {
            const float midRad = startRad + 0.5f * sweepRad;
            if (std::abs(valueRad - midRad) > 0.005f) {
                drawArc(renderer.get(), cx, cy, trackInner, trackOuter,
                        std::min(midRad, valueRad), std::max(midRad, valueRad), activeColor, false);
            }
        } else if (activeColor.a != 0 && t > 0.002f) {
            drawArc(renderer.get(), cx, cy, trackInner, trackOuter, startRad, valueRad, activeColor, false);
        }

        if (dial.knobTexture) {
            const float r = std::max(1.0f, dial.style.tickCount >= 2 && dial.style.track.a == 0
                                               ? (outerR - std::max(2.0f, (dial.style.tickLength > 0.0f ? dial.style.tickLength : d * 0.09f) * 0.55f))
                                               : (trackInner - 1.0f));
            if (dial.style.groundedShadow) {
                drawGroundedKnobShadow(cx, cy, r, dial.style.knobOpacity);
            }
            const auto size = dial.knobTexture->size();
            const detail::ImagePlacement placement{{0, 0, size.x, size.y}, {cx - r, cy - r, 2 * r, 2 * r}};
            if (dial.knobTexture->draw(renderer.get(), placement, ImageSampling::Antialias,
                                       deferBitmapBuilds, 270.0 * t - 135.0, dial.style.knobOpacity)) {
                needsBitmapRefine = true;
            }
        } else {
            if (dial.style.knob.a != 0) {
                const float knobR = std::max(4.0f, trackInner - 1.5f);
                drawFilledCircle(renderer.get(), cx, cy, knobR, dial.style.knob);
            }

            const auto needleColor = (isHovered || isPressed) ? dial.style.indicatorHovered : dial.style.indicator;
            const float cs = std::cos(valueRad);
            const float sn = std::sin(valueRad);
            const float needleLen = trackOuter - 0.5f;
            const float needleStart = needleLen * 0.45f;
            drawThickLine(renderer.get(), cx + cs * needleStart, cy + sn * needleStart,
                          cx + cs * needleLen, cy + sn * needleLen,
                          std::max(1.5f, arcW * 0.72f), needleColor);
        }

        if (dial.style.clickToggle) {
            const bool isOn = t > 0.005f;
            const float ledY = cy + outerR - std::max(1.0f, arcW * 0.45f);
            const float ledR = std::max(1.8f, 2.1f * spacing);
            if (isOn) {
                SDL_Color halo = activeColor;
                halo.a = 90;
                drawFilledCircle(renderer.get(), cx, ledY, ledR * 1.65f, halo);
                drawFilledCircle(renderer.get(), cx, ledY, ledR, activeColor);
            } else {
                drawFilledCircle(renderer.get(), cx, ledY, ledR * 0.9f, SDL_Color{76, 62, 86, 170});
            }
        }

        const auto lineColor = (isFocused || isPressed) ? dial.style.focus : dial.style.border;
        const bool editing = dialEditor && dialEditor->id == dial.id;
        if (!hasText) {
            if (editing) {
                drawDialEditor(bounds);
                return;
            }
            if (isFocused) drawInputLine(bounds.x, bounds.y + bounds.h - 1.0f, bounds.w, lineColor, true);
            return;
        }

        const float textX = bounds.x + pad + d + std::round(kDialTextGap * spacing);
        const float textW = std::max(0.0f, bounds.x + bounds.w - pad - textX);
        const float labelH = dial.label.size().y;
        const float valueH = dial.valueLabel.size().y;
        const float textH = labelH + valueH + 4.0f * spacing;
        const float labelY = SDL_floorf(bounds.y + align(Alignment::Center, bounds.h, textH));
        const float valueY = labelY + labelH + 1.0f;
        const SDL_Rect clip{static_cast<int>(textX), static_cast<int>(bounds.y),
                            static_cast<int>(textW), static_cast<int>(bounds.h)};
        check(SDL_SetRenderClipRect(renderer.get(), &clip), "SDL_SetRenderClipRect (dial)");
        if (dial.label.prepared) {
            if (dial.style.headerBackground.a != 0) {
                color(dial.style.headerBackground);
                const SDL_FRect header{textX, labelY, textW, labelH};
                check(SDL_RenderFillRect(renderer.get(), &header), "SDL_RenderFillRect (dial label)");
            }
            check(TTF_DrawRendererText(dial.label.prepared->text.get(), textX, labelY), "TTF_DrawRendererText (dial label)");
        }
        if (!editing && dial.valueLabel.prepared) {
            check(TTF_DrawRendererText(dial.valueLabel.prepared->text.get(), textX, valueY), "TTF_DrawRendererText (dial value)");
            drawInputLine(textX, valueY + valueH, std::min(textW, dial.valueLabel.size().x),
                          lineColor, isFocused || isPressed);
            if (isHovered && !scrubCursorHidden && valueH >= 14.0f) {
                const float hintOffset = dial.valueLabel.size().x + 7.0f;
                drawScrubHint(textX + hintOffset, valueY + valueH * 0.5f, textW - hintOffset, dial.style.focus);
            }
        } else if (!editing && (isFocused || isPressed)) {
            drawInputLine(textX, labelY + labelH + 1.0f, std::min(textW, dial.label.size().x), lineColor, true);
        }
        check(SDL_SetRenderClipRect(renderer.get(), nullptr), "SDL_SetRenderClipRect (dial reset)");
        if (editing) {
            drawDialEditor({textX, valueY, textW, std::min(bounds.y + bounds.h - valueY,
                                                          std::max(valueH, dialEditor->lineHeight) + 3.0f)});
        }
    }

    void drawSegmentedControl(const SegmentedControlData& seg, SDL_FRect rawBounds)
    {
        const auto bounds = pixelBounds(rawBounds);
        const bool isFocused = seg.id == focused;
        const bool isHovered = seg.id == hovered;

        if (isFocused) {
            const SDL_FRect focusRect{bounds.x - 3.0f, bounds.y - 3.0f, bounds.w + 6.0f, bounds.h + 6.0f};
            color(seg.style.focus);
            check(SDL_RenderRect(renderer.get(), &focusRect), "SDL_RenderRect (segmented focus)");
        }

        if (seg.style.container.a != 0) {
            color(seg.style.container);
            check(SDL_RenderFillRect(renderer.get(), &bounds), "SDL_RenderFillRect (segmented container)");
        }
        if (seg.style.border.a != 0) {
            color(seg.style.border);
            check(SDL_RenderRect(renderer.get(), &bounds), "SDL_RenderRect (segmented border)");
        }

        const float pad = static_cast<float>(seg.style.padding);
        const float innerY = bounds.y + pad;
        const float innerH = std::max(0.0f, bounds.h - 2.0f * pad);
        const int count = static_cast<int>(seg.segments.size());

        // Draw subtle iOS-style vertical dividers between adjacent unselected segments.
        if (seg.style.divider.a != 0 && innerH > 8.0f) {
            color(seg.style.divider);
            for (int i = 1; i < count; ++i) {
                if (i == seg.selectedIndex || i - 1 == seg.selectedIndex) continue;
                const float x = SDL_floorf(bounds.x + pad + static_cast<float>(i) * seg.segmentWidth);
                const SDL_FRect div{x, innerY + 4.0f, 1.0f, innerH - 8.0f};
                check(SDL_RenderFillRect(renderer.get(), &div), "SDL_RenderFillRect (segmented divider)");
            }
        }

        for (int i = 0; i < count; ++i) {
            const SDL_FRect segRect{
                bounds.x + pad + static_cast<float>(i) * seg.segmentWidth,
                innerY,
                seg.segmentWidth,
                innerH,
            };
            if (i == seg.selectedIndex) {
                color(seg.style.selectedBackground);
                check(SDL_RenderFillRect(renderer.get(), &segRect), "SDL_RenderFillRect (segmented active)");
            } else if (isHovered && i == hoveredSegment && seg.style.hoveredBackground.a != 0) {
                color(seg.style.hoveredBackground);
                check(SDL_RenderFillRect(renderer.get(), &segRect), "SDL_RenderFillRect (segmented hover)");
            }
            drawLabel(seg.segments[static_cast<std::size_t>(i)], segRect);
        }
    }

    void paint(const std::vector<Node>& children)
    {
        for (const auto& child : children) {
            if (const auto* label = std::get_if<Label>(&child.content)) {
                drawLabel(*label, child.bounds);
            } else if (const auto* icon = std::get_if<IconData>(&child.content)) {
                drawIcon(*icon->raster, icon->style.tint, child.bounds);
            } else if (const auto* bitmap = std::get_if<BitmapData>(&child.content)) {
                drawBitmap(*bitmap, child.bounds);
            } else if (const auto* viewport = std::get_if<ViewportData>(&child.content)) {
                drawViewport(*viewport, child.bounds);
            } else if (const auto* button = std::get_if<ButtonData>(&child.content)) {
                const auto bounds = pixelBounds(child.bounds);
                auto fill = button->style.background;
                if (button->id == hovered) {
                    fill = button->id == pointerPressed ? button->style.pressed : button->style.hovered;
                }
                if (button->style.onReorder && !pointerPressed.empty()) {
                    if (auto* src = findInteractive(focusables, pointerPressed)) {
                        const auto* drag = std::get_if<ButtonData>(&src->content);
                        if (drag && drag->style.onReorder && drag->style.reorderGroup == button->style.reorderGroup) {
                            if (drag->id == button->id) fill = button->style.pressed;
                            else if (reorderTarget(*drag, reorderPoint) == button->id) {
                                fill = button->style.hovered;
                                if (button->style.reorderBounds) {
                                    const auto rect = pixelBounds(button->style.reorderBounds());
                                    color(button->style.leadingIcon.tint);
                                    check(SDL_RenderRect(renderer.get(), &rect), "SDL_RenderRect (drop target)");
                                }
                            } else fill = button->style.background;
                        }
                    }
                }
                if (button->id == focused) {
                    const SDL_FRect border{bounds.x - 3, bounds.y - 3, bounds.w + 6, bounds.h + 6};
                    color(button->style.focus);
                    check(SDL_RenderRect(renderer.get(), &border), "SDL_RenderRect");
                }
                if (fill.a != 0) {
                    color(fill);
                    check(SDL_RenderFillRect(renderer.get(), &bounds), "SDL_RenderFillRect");
                }
                if (button->style.border.a != 0 && button->style.borderWidth > 0) {
                    color(button->style.border);
                    for (int i = 0; i < button->style.borderWidth; ++i) {
                        const auto inset = static_cast<float>(i);
                        const SDL_FRect rect{bounds.x + inset, bounds.y + inset,
                                             std::max(0.0f, bounds.w - 2.0f * inset),
                                             std::max(0.0f, bounds.h - 2.0f * inset)};
                        check(SDL_RenderRect(renderer.get(), &rect), "SDL_RenderRect (button border)");
                    }
                }
                drawButtonContent(*button, child.bounds);
            } else if (const auto* field = std::get_if<TextFieldData>(&child.content)) {
                drawTextField(*field, child.bounds);
            } else if (const auto* area = std::get_if<TextAreaData>(&child.content)) {
                drawTextArea(*area, child.bounds);
            } else if (const auto* slider = std::get_if<SliderData>(&child.content)) {
                drawSlider(*slider, child.bounds);
            } else if (const auto* dial = std::get_if<DialData>(&child.content)) {
                drawDial(*dial, child.bounds);
            } else if (const auto* seg = std::get_if<SegmentedControlData>(&child.content)) {
                drawSegmentedControl(*seg, child.bounds);
            } else if (std::holds_alternative<DialogData>(child.content)) {
                // Painted in topmost overlay pass
            } else {
                const auto& layout = std::get<LinearLayoutData>(child.content);
                if (layout.surfaceTexture) {
                    const auto rect = pixelBounds(child.bounds);
                    const auto size = layout.surfaceTexture->size();
                    const detail::ImagePlacement placement{{0, 0, size.x, size.y}, rect};
                    if (layout.surfaceTexture->draw(renderer.get(), placement, ImageSampling::Antialias,
                                                    deferBitmapBuilds)) {
                        needsBitmapRefine = true;
                    }
                } else if (layout.style.surface.background.a) {
                    const auto& surface = layout.style.surface;
                    const auto rect = pixelBounds(child.bounds);
                    const int radius = std::clamp(surface.cornerRadius, 0, static_cast<int>(std::min(rect.w, rect.h) / 2));
                    color(surface.background);
                    if (!radius) {
                        check(SDL_RenderFillRect(renderer.get(), &rect), "SDL_RenderFillRect (layout)");
                    } else {
                        // Non-overlapping spans preserve translucency at rounded corners.
                        const float r = static_cast<float>(radius);
                        std::vector<SDL_FRect> spans;
                        spans.reserve(2 * radius + 1);
                        spans.push_back({rect.x, rect.y + r, rect.w, rect.h - 2 * r});
                        for (int i = 0; i < radius; ++i) {
                            const float y = r - i - 0.5f;
                            const float dx = std::round(r - std::sqrt(r * r - y * y));
                            spans.push_back({rect.x + dx, rect.y + i, rect.w - 2 * dx, 1});
                            spans.push_back({rect.x + dx, rect.y + rect.h - i - 1, rect.w - 2 * dx, 1});
                        }
                        check(SDL_RenderFillRects(renderer.get(), spans.data(), static_cast<int>(spans.size())),
                              "SDL_RenderFillRects (rounded layout)");
                    }
                }
                paint(layout.children);
            }
        }
    }

    void paintDialogs(const std::vector<Node>& children)
    {
        for (const auto& child : children) {
            if (const auto* dlg = std::get_if<DialogData>(&child.content)) {
                check(SDL_SetRenderDrawBlendMode(renderer.get(), SDL_BLENDMODE_BLEND), "SDL_SetRenderDrawBlendMode");
                if (dlg->style.backdrop.a != 0) {
                    color(dlg->style.backdrop);
                    check(SDL_RenderFillRect(renderer.get(), &child.bounds), "SDL_RenderFillRect (dialog backdrop)");
                }
                const auto card = pixelBounds(dlg->cardBounds);
                if (dlg->style.background.a != 0) {
                    color(dlg->style.background);
                    check(SDL_RenderFillRect(renderer.get(), &card), "SDL_RenderFillRect (dialog background)");
                }
                if (dlg->style.border.a != 0 && dlg->style.borderWidth > 0) {
                    color(dlg->style.border);
                    for (int i = 0; i < dlg->style.borderWidth; ++i) {
                        const auto inset = static_cast<float>(i);
                        const SDL_FRect rect{card.x + inset, card.y + inset,
                                             std::max(0.0f, card.w - 2.0f * inset),
                                             std::max(0.0f, card.h - 2.0f * inset)};
                        check(SDL_RenderRect(renderer.get(), &rect), "SDL_RenderRect (dialog border)");
                    }
                }
                paint(dlg->children);
            } else if (const auto* layout = std::get_if<LinearLayoutData>(&child.content)) {
                paintDialogs(layout->children);
            }
        }
    }

    void refreshSize()
    {
        WindowSize size;
        check(SDL_GetRenderOutputSize(renderer.get(), &size.width, &size.height), "SDL_GetRenderOutputSize");
        if (!(drawableSize.get() == size)) {
            drawableSize.set(size);
            layoutDirty = true;
            redraw = true;
        }
    }

    Uint64 exposeIntervalNs() const
    {
        const auto display = SDL_GetDisplayForWindow(window.get());
        if (const auto* mode = display ? SDL_GetCurrentDisplayMode(display) : nullptr;
            mode && mode->refresh_rate > 1.0f) {
            return static_cast<Uint64>(1'000'000'000.0 / mode->refresh_rate);
        }
        return 16'666'667;
    }

    void initVulkanSync()
    {
        const char* name = SDL_GetRendererName(renderer.get());
        if (!name || std::string_view(name) != "vulkan") return;
        const auto props = SDL_GetRendererProperties(renderer.get());
        auto* vkInstance = SDL_GetPointerProperty(props, SDL_PROP_RENDERER_VULKAN_INSTANCE_POINTER, nullptr);
        auto* vkDevice = SDL_GetPointerProperty(props, SDL_PROP_RENDERER_VULKAN_DEVICE_POINTER, nullptr);
        const auto queueFamily = static_cast<Uint32>(
            SDL_GetNumberProperty(props, SDL_PROP_RENDERER_VULKAN_GRAPHICS_QUEUE_FAMILY_INDEX_NUMBER, 0));
        if (!vkInstance || !vkDevice) return;

        using PfnGetInstProc = void* (SDLCALL *)(void*, const char*);
        using PfnGetDeviceQueue = void (SDLCALL *)(void*, Uint32, Uint32, void**);
        auto getProc = reinterpret_cast<PfnGetInstProc>(SDL_Vulkan_GetVkGetInstanceProcAddr());
        if (!getProc) return;
        auto getQueue = reinterpret_cast<PfnGetDeviceQueue>(getProc(vkInstance, "vkGetDeviceQueue"));
        auto waitIdle = reinterpret_cast<int (SDLCALL *)(void*)>(getProc(vkInstance, "vkQueueWaitIdle"));
        if (!getQueue || !waitIdle) return;

        void* queue = nullptr;
        getQueue(vkDevice, queueFamily, 0, &queue);
        if (queue) {
            vkGraphicsQueue = queue;
            vkQueueWaitIdleFn = waitIdle;
        }
    }

    void draw(WindowSize size)
    {
        if (size.width <= 0 || size.height <= 0 || (SDL_GetWindowFlags(window.get()) & SDL_WINDOW_MINIMIZED)) return;

        // SDL 3.2.28's Vulkan renderer resets currentVertexBuffer = 0 each frame while
        // keeping 2 frames in flight. Waiting for the previous frame's queue submission
        // prevents CPU-GPU vertex buffer corruption during rapid UI updates (dials/typing/hover).
        if (hasPresentedFrame && vkQueueWaitIdleFn && vkGraphicsQueue) {
            vkQueueWaitIdleFn(vkGraphicsQueue);
        }

        const auto frameStart = SDL_GetTicksNS();
        if (layoutDirty) {
            layout(size);
            layoutDirty = false;
        }
        needsBitmapRefine = false;
        const auto clearColor = detail::sameColor(options.background, WindowOptions{}.background)
            ? options.colorScheme.background
            : options.background;
        color(clearColor);
        check(SDL_RenderClear(renderer.get()), "SDL_RenderClear");
        paint(nodes);
        paintDialogs(nodes);
        check(SDL_RenderPresent(renderer.get()), "SDL_RenderPresent");
        hasPresentedFrame = true;
        lastFrameStart = frameStart;
        redraw = false;
    }

    static bool SDLCALL onExpose(void* userdata, SDL_Event* event) noexcept
    {
        if (event->type != SDL_EVENT_WINDOW_EXPOSED || !SDL_IsMainThread()) return true;
        auto& self = *static_cast<Impl*>(userdata);
        if (self.open && event->window.windowID == self.windowId && !self.updating && !self.renderError) {
            const auto now = SDL_GetTicksNS();
            if (self.lastExposeFrame != 0 && now - self.lastExposeFrame < self.exposeIntervalNs()) {
                return true;
            }
            try {
                struct DeferScope {
                    bool& flag;
                    bool previous;
                    explicit DeferScope(bool& target) : flag(target), previous(target) { flag = true; }
                    ~DeferScope() { flag = previous; }
                } defer(self.deferBitmapBuilds);
                // The native resize loop may block event polling. Paint changed sizes here,
                // and let the queued event request any same-size repaint.
                const auto before = self.lastFrameStart;
                self.update();
                if (self.lastFrameStart != before) {
                    self.lastExposeFrame = SDL_GetTicksNS();
                }
            } catch (...) {
                self.renderError = std::current_exception();
            }
        }
        return true;
    }

    static Node* findInteractive(const std::vector<Node*>& list, const std::string& id)
    {
        for (auto* node : list) {
            if (interactiveId(*node) == id) return node;
        }
        return nullptr;
    }

    std::string interactiveAt(float x, float y) const
    {
        const SDL_FPoint point{x, y};
        for (const auto* node : focusables) {
            const auto bounds = pixelBounds(node->bounds);
            if (SDL_PointInRectFloat(&point, &bounds)) return interactiveId(*node);
        }
        return {};
    }

    bool isTextFieldFocused() const
    {
        const auto* node = findInteractive(focusables, focused);
        if (!node) return false;
        if (dialEditor && dialEditor->id == focused) return true;
        if (std::holds_alternative<TextFieldData>(node->content)) return true;
        if (const auto* area = std::get_if<TextAreaData>(&node->content)) {
            return !area->style.readOnly && static_cast<bool>(area->onValueChange);
        }
        return false;
    }

    void syncTextInput()
    {
        const bool want = isTextFieldFocused();
        if (want && !textInputActive) {
            SDL_StartTextInput(window.get());
            textInputActive = true;
        } else if (!want && textInputActive) {
            SDL_StopTextInput(window.get());
            textInputActive = false;
        }
        if (want) {
            if (const auto* node = findInteractive(focusables, focused)) {
                const auto b = pixelBounds(node->bounds);
                const SDL_Rect area{
                    static_cast<int>(b.x), static_cast<int>(b.y),
                    static_cast<int>(b.w), static_cast<int>(b.h),
                };
                SDL_SetTextInputArea(window.get(), &area, 0);
            }
        }
    }

    void setFocus(std::string id)
    {
        if (focused == id) return;
        finishDialEdit(true);
        focused = std::move(id);
        syncTextInput();
        redraw = true;
    }

    void moveFocus(bool backwards)
    {
        if (focusables.empty()) return;
        const auto current = std::find(focusables.begin(), focusables.end(), findInteractive(focusables, focused));
        std::size_t index = backwards ? focusables.size() - 1 : 0;
        if (current != focusables.end()) {
            const auto previous = static_cast<std::size_t>(current - focusables.begin());
            index = (previous + (backwards ? focusables.size() - 1 : 1)) % focusables.size();
        }
        auto nextId = interactiveId(*focusables[index]);
        if (const auto* field = std::get_if<TextFieldData>(&focusables[index]->content)) {
            auto& edit = textEdits[field->id];
            edit.caret = field->text.value.size();
            edit.anchor = edit.caret;
        }
        setFocus(std::move(nextId));
    }

    void activate(const std::string& id)
    {
        if (const auto* node = findInteractive(focusables, id)) {
            if (const auto* button = std::get_if<ButtonData>(&node->content)) {
                const auto onClick = button->onClick;
                onClick();
            }
        }
    }

    void applyTextEdit(const TextFieldData& field, TextEditState& edit, std::string replacement)
    {
        std::string next = field.text.value;
        const std::size_t start = std::min(clampUtf8(next, edit.caret), clampUtf8(next, edit.anchor));
        const std::size_t end = std::max(clampUtf8(next, edit.caret), clampUtf8(next, edit.anchor));
        next.replace(start, end - start, replacement);
        if (field.integerRange) {
            auto first = next.begin();
            if (first != next.end() && *first == '-' && field.integerRange->minValue < 0) ++first;
            if (!std::all_of(first, next.end(), [](char ch) { return ch >= '0' && ch <= '9'; })) return;
        }
        edit.caret = start + replacement.size();
        edit.anchor = edit.caret;
        redraw = true;
        if (next != field.text.value) {
            const auto onChange = field.onValueChange;
            onChange(std::move(next));
        }
    }

    void handleTextInput(const char* text)
    {
        auto* node = findInteractive(focusables, focused);
        if (!node || !text || *text == '\0') return;
        const auto* field = dialEditor ? &*dialEditor : std::get_if<TextFieldData>(&node->content);
        if (field) {
            const auto clean = stripLineBreaks(text);
            if (clean.empty()) return;
            applyTextEdit(*field, textEdits[field->id], clean);
        } else if (const auto* area = std::get_if<TextAreaData>(&node->content)) {
            if (area->style.readOnly || !area->onValueChange) return;
            std::string next = area->value + text;
            const auto onChange = area->onValueChange;
            onChange(std::move(next));
        }
    }

    void handleTextAreaKey(const SDL_KeyboardEvent& key)
    {
        auto* node = findInteractive(focusables, focused);
        if (!node) return;
        const auto* area = std::get_if<TextAreaData>(&node->content);
        if (!area) return;

        const bool ctrl = (key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
        if (ctrl && key.key == SDLK_C) {
            SDL_SetClipboardText(area->value.c_str());
            return;
        }
        if (area->style.readOnly || !area->onValueChange) return;

        if (ctrl && key.key == SDLK_V) {
            if (char* clip = SDL_GetClipboardText()) {
                std::string next = area->value + clip;
                SDL_free(clip);
                const auto onChange = area->onValueChange;
                onChange(std::move(next));
            }
        } else if (key.key == SDLK_RETURN || key.key == SDLK_KP_ENTER) {
            std::string next = area->value + '\n';
            const auto onChange = area->onValueChange;
            onChange(std::move(next));
        } else if (key.key == SDLK_BACKSPACE && !area->value.empty()) {
            std::string next = area->value.substr(0, prevUtf8(area->value, area->value.size()));
            const auto onChange = area->onValueChange;
            onChange(std::move(next));
        }
    }

    void handleTextKey(const TextFieldData& data, const SDL_KeyboardEvent& key)
    {
        const auto* field = &data;

        auto& edit = textEdits[field->id];
        const auto& value = field->text.value;
        edit.caret = clampUtf8(value, edit.caret);
        edit.anchor = clampUtf8(value, edit.anchor);
        const bool shift = (key.mod & SDL_KMOD_SHIFT) != 0;
        const bool ctrl = (key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;

        if (ctrl) {
            if (key.key == SDLK_A) {
                edit.anchor = 0;
                edit.caret = value.size();
                redraw = true;
            } else if (key.key == SDLK_C || key.key == SDLK_X) {
                if (edit.caret != edit.anchor) {
                    const std::size_t start = std::min(edit.caret, edit.anchor);
                    const std::size_t end = std::max(edit.caret, edit.anchor);
                    SDL_SetClipboardText(value.substr(start, end - start).c_str());
                    if (key.key == SDLK_X) applyTextEdit(*field, edit, {});
                }
            } else if (key.key == SDLK_V) {
                if (char* clip = SDL_GetClipboardText()) {
                    const auto clean = stripLineBreaks(clip);
                    SDL_free(clip);
                    if (!clean.empty()) applyTextEdit(*field, edit, clean);
                }
            }
            return;
        }

        switch (key.key) {
        case SDLK_LEFT:
            if (!shift && edit.caret != edit.anchor) {
                edit.caret = std::min(edit.caret, edit.anchor);
            } else {
                edit.caret = prevUtf8(value, edit.caret);
            }
            if (!shift) edit.anchor = edit.caret;
            redraw = true;
            break;
        case SDLK_RIGHT:
            if (!shift && edit.caret != edit.anchor) {
                edit.caret = std::max(edit.caret, edit.anchor);
            } else {
                edit.caret = nextUtf8(value, edit.caret);
            }
            if (!shift) edit.anchor = edit.caret;
            redraw = true;
            break;
        case SDLK_HOME:
            edit.caret = 0;
            if (!shift) edit.anchor = edit.caret;
            redraw = true;
            break;
        case SDLK_END:
            edit.caret = value.size();
            if (!shift) edit.anchor = edit.caret;
            redraw = true;
            break;
        case SDLK_BACKSPACE:
            if (edit.caret != edit.anchor) {
                applyTextEdit(*field, edit, {});
            } else if (edit.caret > 0) {
                edit.anchor = prevUtf8(value, edit.caret);
                applyTextEdit(*field, edit, {});
            }
            break;
        case SDLK_DELETE:
            if (edit.caret != edit.anchor) {
                applyTextEdit(*field, edit, {});
            } else if (edit.caret < value.size()) {
                edit.anchor = nextUtf8(value, edit.caret);
                applyTextEdit(*field, edit, {});
            }
            break;
        }
    }

    void updateSliderValue(const SliderData& slider, float next)
    {
        if (next == slider.value) return;
        const auto onChange = slider.onValueChange;
        onChange(next);
    }

    void handleSliderKey(const SDL_KeyboardEvent& key)
    {
        auto* node = findInteractive(focusables, focused);
        if (!node) return;
        const auto* slider = std::get_if<SliderData>(&node->content);
        if (!slider) return;

        const float range = slider->maxValue - slider->minValue;
        const bool fine = (key.mod & SDL_KMOD_SHIFT) != 0;
        const float delta = slider->style.step > 0.0f ? slider->style.step : range * (fine ? 0.01f : 0.05f);
        float next = slider->value;
        switch (key.key) {
        case SDLK_LEFT:
        case SDLK_DOWN:
            next = quantizeSlider(slider->value - delta, slider->minValue, slider->maxValue, slider->style.step);
            break;
        case SDLK_RIGHT:
        case SDLK_UP:
            next = quantizeSlider(slider->value + delta, slider->minValue, slider->maxValue, slider->style.step);
            break;
        case SDLK_HOME:
            next = slider->minValue;
            break;
        case SDLK_END:
            next = slider->maxValue;
            break;
        default:
            return;
        }
        updateSliderValue(*slider, next);
    }

    void beginScrub(float x, float y, double value)
    {
        if (scrubCursorHidden) return;
        scrubLast = {x, y};
        scrubValue = value;
        scrubPublishedValue = value;
        SDL_GetMouseState(&scrubGrabWindowX, &scrubGrabWindowY);
        if (!embedded) {
            scrubRelativeMode = SDL_SetWindowRelativeMouseMode(window.get(), true);
            if (!scrubRelativeMode) scrubMouseCaptured = SDL_CaptureMouse(true);
        }
        SDL_HideCursor();
        scrubCursorHidden = true;
    }

    void releaseScrubCursor()
    {
        if (scrubMouseCaptured) {
            SDL_CaptureMouse(false);
            scrubMouseCaptured = false;
        }
        if (!scrubCursorHidden) return;
        if (scrubRelativeMode) {
            SDL_SetWindowRelativeMouseMode(window.get(), false);
            scrubRelativeMode = false;
        }
        if (SDL_GetMouseFocus() == window.get()) {
            SDL_WarpMouseInWindow(window.get(), scrubGrabWindowX, scrubGrabWindowY);
        }
        SDL_ShowCursor();
        scrubCursorHidden = false;
    }

    float scrubDelta(const SDL_MouseMotionEvent& motion, bool allowHorizontal)
    {
        const bool relative = scrubRelativeMode && (motion.xrel != 0.0f || motion.yrel != 0.0f);
        const float dx = relative ? motion.xrel : motion.x - scrubLast.x;
        const float dy = relative ? -motion.yrel : scrubLast.y - motion.y;
        scrubLast = {motion.x, motion.y};
        return allowHorizontal && std::abs(dx) > std::abs(dy) ? dx : dy;
    }

    bool shiftHeld() const
    {
#ifdef _WIN32
        if (embedded) return GetKeyState(VK_SHIFT) < 0;
#endif
        return (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
    }

    void beginIntegerScrub(const TextFieldData& field, float x, float y)
    {
        const auto& range = *field.integerRange;
        const auto& draft = field.text.value;
        const auto end = draft.data() + draft.size();
        int value = 0;
        const auto parsed = std::from_chars(draft.data(), end, value);
        if (parsed.ec == std::errc::result_out_of_range) {
            value = draft.front() == '-' ? range.minValue : range.maxValue;
        } else if (parsed.ec != std::errc{} || parsed.ptr != end) {
            value = range.minValue;
        }
        beginScrub(x, y, std::clamp(value, range.minValue, range.maxValue));
    }

    void scrubInteger(const TextFieldData& field, float delta, bool fine)
    {
        if (delta == 0.0f) return;
        const auto& range = *field.integerRange;
        scrubValue = std::clamp(scrubValue + delta * (fine ? 0.2 : 1.0),
                                static_cast<double>(range.minValue), static_cast<double>(range.maxValue));
        const int next = static_cast<int>(std::round(scrubValue));
        if (scrubPublishedValue != next) {
            scrubPublishedValue = next;
            const auto onChange = field.onValueChange;
            onChange(std::to_string(next));
        }
    }

    void updateDialValue(const DialData& dial, float next)
    {
        const float quantized = quantizeSlider(next, dial.minValue, dial.maxValue, dial.style.step);
        if (quantized == dial.value) return;
        const auto onChange = dial.onValueChange;
        onChange(quantized);
    }

    void drawDialEditor(SDL_FRect bounds)
    {
        if (bounds.w <= 0.0f || bounds.h <= 0.0f) return;
        prepareLabel(dialEditor->text);
        drawTextField(*dialEditor, bounds);
    }

    void startDialEdit(const DialData& dial)
    {
        if (!dialEditor) {
            char buffer[48];
            const auto number = std::to_chars(buffer, buffer + sizeof(buffer), dial.value);
            auto& editor = dialEditor.emplace();
            editor.id = dial.id;
            editor.style.text = dial.style.valueStyle;
            editor.style.horizontalPadding = 0;
            editor.style.verticalPadding = 0;
            editor.style.background = options.colorScheme.background;
            editor.style.hovered = editor.style.background;
            editor.style.focus = dial.style.focus;
            editor.style.cursor = dial.style.valueStyle.color;
            editor.style.selection = {dial.style.focus.r, dial.style.focus.g, dial.style.focus.b, 115};
            editor.text = {std::string(buffer, number.ptr), editor.style.text, {}};
            editor.font = getFont(editor.style.text);
            editor.lineHeight = static_cast<float>(TTF_GetFontHeight(editor.font));
            editor.onValueChange = [this](std::string value) {
                dialEditor->text.value = std::move(value);
                dialEditor->text.prepared.reset();
            };
        }
        textEdits[dial.id] = {dialEditor->text.value.size(), 0, 0.0f};
        syncTextInput();
        redraw = true;
    }

    void finishDialEdit(bool commit)
    {
        if (!dialEditor) return;
        auto editor = std::move(*dialEditor);
        dialEditor.reset();
        textEdits.erase(editor.id);
        syncTextInput();
        redraw = true;
        if (!commit) return;

        const auto* node = findInteractive(focusables, editor.id);
        const auto* dial = node ? std::get_if<DialData>(&node->content) : nullptr;
        if (!dial) return;
        std::string_view input = editor.text.value;
        const auto start = input.find_first_not_of(" \t\r\n");
        if (start == std::string_view::npos) return;
        input = input.substr(start, input.find_last_not_of(" \t\r\n") - start + 1);
        if (input.front() == '+') {
            input.remove_prefix(1);
            if (input.empty() || input.front() == '-') return;
        }
        double value = 0.0;
        const auto end = input.data() + input.size();
        const auto parsed = std::from_chars(input.data(), end, value);
        if (parsed.ptr != end) return;
        if (parsed.ec == std::errc::result_out_of_range) {
            // The syntax is valid. Numeric extraction saturates on overflow and rounds underflow to zero.
            std::istringstream number{std::string(input)};
            number.imbue(std::locale::classic());
            number >> value;
            if (std::isinf(value)) value = std::copysign(std::numeric_limits<double>::max(), value);
        } else if (parsed.ec != std::errc{}) {
            return;
        }
        if (!std::isfinite(value)) return;

        const float next = value <= dial->minValue ? dial->minValue
            : value >= dial->maxValue ? dial->maxValue
            : quantizeSlider(static_cast<float>(value), dial->minValue, dial->maxValue, dial->style.step);
        if (next != dial->value) {
            const auto onChange = dial->onValueChange;
            onChange(next);
        }
    }

    void handleDialKey(const SDL_KeyboardEvent& key)
    {
        auto* node = findInteractive(focusables, focused);
        if (!node) return;
        const auto* dial = std::get_if<DialData>(&node->content);
        if (!dial) return;

        const float range = dial->maxValue - dial->minValue;
        const bool fine = (key.mod & SDL_KMOD_SHIFT) != 0;
        const float delta = dial->style.step > 0.0f ? dial->style.step : range * (fine ? 0.01f : 0.05f);
        switch (key.key) {
        case SDLK_RETURN:
        case SDLK_KP_ENTER:
            if (!key.repeat) startDialEdit(*dial);
            break;
        case SDLK_LEFT:
        case SDLK_DOWN:
            updateDialValue(*dial, dial->value - delta);
            break;
        case SDLK_RIGHT:
        case SDLK_UP:
            updateDialValue(*dial, dial->value + delta);
            break;
        case SDLK_HOME:
            updateDialValue(*dial, dial->minValue);
            break;
        case SDLK_END:
            updateDialValue(*dial, dial->maxValue);
            break;
        case SDLK_BACKSPACE:
        case SDLK_DELETE:
            if (dial->style.hasDefaultValue) updateDialValue(*dial, dial->style.defaultValue);
            break;
        }
    }

    void handleWheel(const SDL_MouseWheelEvent& wheel)
    {
        SDL_Event event{};
        event.wheel = wheel;
        check(SDL_ConvertEventToRenderCoordinates(renderer.get(), &event), "Wheel coordinates");
        const auto hit = interactiveAt(event.wheel.mouse_x, event.wheel.mouse_y);
        if (const auto* target = findInteractive(focusables, hit)) {
            if (const auto* view = std::get_if<ViewportData>(&target->content); view && view->style.onScroll) {
                const float sign = wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1.0f : 1.0f;
                hovered = hit;
                if (shiftHeld() && wheel.x == 0) view->style.onScroll(sign * wheel.y, 0);
                else view->style.onScroll(sign * wheel.x, sign * wheel.y);
                redraw = true;
                return;
            }
        }
        if (wheel.y == 0.0f) return;
        const auto targetId = !hovered.empty() ? hovered : focused;
        auto* node = findInteractive(focusables, targetId);
        if (!node) return;
        if (const auto* area = std::get_if<TextAreaData>(&node->content)) {
            auto& scrollY = textAreaScrollY[area->id];
            scrollY = std::max(0.0f, scrollY - wheel.y * 24.0f);
            redraw = true;
            return;
        }
        const auto* dial = std::get_if<DialData>(&node->content);
        if (!dial) return;
        if (dialEditor && dialEditor->id == dial->id) return;

        const float range = dial->maxValue - dial->minValue;
        const bool fine = shiftHeld();
        const float step = dial->style.step > 0.0f
            ? dial->style.step
            : range * (fine ? 0.025f * dial->style.fineMultiplier : 0.025f);
        updateDialValue(*dial, dial->value + wheel.y * step);
    }

    void handleSegmentedKey(const SDL_KeyboardEvent& key)
    {
        auto* node = findInteractive(focusables, focused);
        if (!node) return;
        const auto* seg = std::get_if<SegmentedControlData>(&node->content);
        if (!seg || seg->segments.empty()) return;

        const int count = static_cast<int>(seg->segments.size());
        int next = seg->selectedIndex;
        switch (key.key) {
        case SDLK_LEFT:
        case SDLK_UP:
            next = std::max(0, seg->selectedIndex - 1);
            break;
        case SDLK_RIGHT:
        case SDLK_DOWN:
            next = std::min(count - 1, seg->selectedIndex + 1);
            break;
        case SDLK_HOME:
            next = 0;
            break;
        case SDLK_END:
            next = count - 1;
            break;
        default:
            return;
        }
        if (next != seg->selectedIndex) {
            const auto onSelect = seg->onSelect;
            onSelect(next);
        }
    }

    void handleEvent(const SDL_Event& source)
    {
        if (!open) return;
        if (source.type == SDL_EVENT_QUIT) {
            if (!embedded) close();
            return;
        }
        if (SDL_GetWindowFromEvent(&source) != window.get()) return;

        switch (source.type) {
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            close();
            break;
        case SDL_EVENT_WINDOW_EXPOSED:
            // An expose queued during resizing can arrive after we already painted it.
            if (!source.window.timestamp || source.window.timestamp > lastFrameStart) redraw = true;
            break;
        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            refreshSize();
            break;
        case SDL_EVENT_WINDOW_MAXIMIZED:
        case SDL_EVENT_WINDOW_RESTORED:
            refreshSize();
            redraw = true;
            break;
        case SDL_EVENT_WINDOW_MOUSE_LEAVE:
            hovered.clear();
            restoreHoverCursor();
            redraw = true;
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            finishDialEdit(true);
            releaseScrubCursor();
            hovered.clear();
            restoreHoverCursor();
            pointerPressed.clear();
            pointerButton = 0;
            if (textInputActive) {
                SDL_StopTextInput(window.get());
                textInputActive = false;
            }
            redraw = true;
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
            syncTextInput();
            break;
        case SDL_EVENT_RENDER_DEVICE_RESET:
            resetRendererResources();
            break;
        case SDL_EVENT_RENDER_DEVICE_LOST:
            throw std::runtime_error("The SDL rendering device was lost.");
        case SDL_EVENT_MOUSE_MOTION:
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            handlePointer(source);
            break;
        case SDL_EVENT_MOUSE_WHEEL:
            handleWheel(source.wheel);
            break;
        case SDL_EVENT_TEXT_INPUT:
            handleTextInput(source.text.text);
            break;
        case SDL_EVENT_KEY_DOWN:
            if (activeDialog && source.key.key == SDLK_ESCAPE && !source.key.repeat) {
                if (auto dismiss = activeDialog->onDismiss) dismiss();
                break;
            }
            if (source.key.key == SDLK_TAB) {
                if (!source.key.repeat) moveFocus((source.key.mod & SDL_KMOD_SHIFT) != 0);
            } else if (dialEditor) {
                if (source.key.key == SDLK_RETURN || source.key.key == SDLK_KP_ENTER) finishDialEdit(true);
                else if (source.key.key == SDLK_ESCAPE) finishDialEdit(false);
                else handleTextKey(*dialEditor, source.key);
            } else if (auto* node = findInteractive(focusables, focused)) {
                if (const auto* field = std::get_if<TextFieldData>(&node->content)) {
                    if (!source.key.repeat &&
                        (source.key.key == SDLK_RETURN || source.key.key == SDLK_KP_ENTER) &&
                        field->style.onSubmit) {
                        const auto submit = field->style.onSubmit;
                        submit();
                    } else {
                        handleTextKey(*field, source.key);
                    }
                } else if (std::holds_alternative<TextAreaData>(node->content)) {
                    handleTextAreaKey(source.key);
                } else if (std::holds_alternative<SliderData>(node->content)) {
                    handleSliderKey(source.key);
                } else if (std::holds_alternative<DialData>(node->content)) {
                    handleDialKey(source.key);
                } else if (std::holds_alternative<SegmentedControlData>(node->content)) {
                    if (!source.key.repeat) handleSegmentedKey(source.key);
                } else if (!source.key.repeat &&
                           (source.key.key == SDLK_RETURN || source.key.key == SDLK_KP_ENTER ||
                            source.key.key == SDLK_SPACE)) {
                    activate(focused);
                }
            }
            break;
        }
    }

    void placeTextCaret(const TextFieldData& field, SDL_FRect bounds, float x, bool selectAll)
    {
        auto& edit = textEdits[field.id];
        if (selectAll) {
            edit.anchor = 0;
            edit.caret = field.text.value.size();
        } else {
            const float localX = x - (bounds.x + static_cast<float>(field.style.horizontalPadding)) + edit.scrollX;
            edit.caret = hitTestText(field.font, field.text.value, localX);
            edit.anchor = edit.caret;
        }
    }

    void handlePointer(SDL_Event event)
    {
        const bool motion = event.type == SDL_EVENT_MOUSE_MOTION;
        if (!motion) {
            if (event.button.button != SDL_BUTTON_LEFT && event.button.button != SDL_BUTTON_MIDDLE) return;
            if (pointerButton != 0 && pointerButton != event.button.button) return;
        }
        check(SDL_ConvertEventToRenderCoordinates(renderer.get(), &event), "SDL_ConvertEventToRenderCoordinates");
        const float x = motion ? event.motion.x : event.button.x;
        const float y = motion ? event.motion.y : event.button.y;
        const bool scrubbing = motion && scrubCursorHidden;
        const bool draggingViewport = motion && !pointerPressed.empty() && [&] {
            const auto* pressedNode = findInteractive(focusables, pointerPressed);
            const auto* view = pressedNode ? std::get_if<ViewportData>(&pressedNode->content) : nullptr;
            return view && (view->style.onScroll || view->style.onPointer);
        }();
        const auto hit = (scrubbing || draggingViewport) ? pointerPressed : interactiveAt(x, y);
        int nextSegment = -1;
        if (!scrubbing) {
            if (const auto* hitNode = findInteractive(focusables, hit)) {
                if (const auto* seg = std::get_if<SegmentedControlData>(&hitNode->content)) {
                    nextSegment = segmentIndexAt(*seg, pixelBounds(hitNode->bounds), x);
                }
            }
        }
        if (hovered != hit || hoveredSegment != nextSegment) {
            const bool enteredNew = hovered != hit;
            hovered = hit;
            hoveredSegment = nextSegment;
            syncHoverCursor();
            redraw = true;
            if (enteredNew && !scrubbing && pointerPressed.empty() && !activeDialog) {
                if (const auto* hitNode = findInteractive(focusables, hit)) {
                    if (const auto* btn = std::get_if<ButtonData>(&hitNode->content); btn && btn->style.onHover) {
                        const auto onHover = btn->style.onHover;
                        onHover();
                    }
                }
            }
        }
        if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
            if (activeDialog && event.button.button == SDL_BUTTON_LEFT) {
                const SDL_FPoint pt{x, y};
                const auto card = pixelBounds(activeDialog->cardBounds);
                if (!SDL_PointInRectFloat(&pt, &card)) {
                    if (auto dismiss = activeDialog->onDismiss) dismiss();
                    redraw = true;
                    return;
                }
            }
            auto* node = findInteractive(focusables, hit);
            const auto* field = node ? std::get_if<TextFieldData>(&node->content) : nullptr;
            const auto* viewport = node ? std::get_if<ViewportData>(&node->content) : nullptr;
            const bool middle = event.button.button == SDL_BUTTON_MIDDLE;
            if (middle && (!node || !(std::holds_alternative<DialData>(node->content) ||
                                     (field && field->integerRange) ||
                                     (viewport && viewport->style.onScroll)))) return;
            reorderPoint = {x, y};
            pointerPressed = hit;
            pointerButton = event.button.button;
            const bool integerField = field && field->integerRange;
            if (!integerField) setFocus(hit);
            if (node) {
                if (viewport && viewport->style.onPointer && event.button.button == SDL_BUTTON_LEFT) {
                    const auto b = pixelBounds(node->bounds);
                    const float u = b.w > 0.0f ? std::clamp((x - b.x) / b.w, 0.0f, 1.0f) : 0.0f;
                    const float v = b.h > 0.0f ? std::clamp((y - b.y) / b.h, 0.0f, 1.0f) : 0.0f;
                    if (!embedded) scrubMouseCaptured = SDL_CaptureMouse(true);
                    const auto onPointer = viewport->style.onPointer;
                    onPointer(u, v, 0);
                } else if (viewport && viewport->style.onScroll) {
                    scrubLast = {x, y};
                    if (!embedded) scrubMouseCaptured = SDL_CaptureMouse(true);
                } else if (const auto* slider = std::get_if<SliderData>(&node->content)) {
                    updateSliderValue(*slider, sliderValueFromX(*slider, pixelBounds(node->bounds), x));
                } else if (const auto* dial = std::get_if<DialData>(&node->content)) {
                    const float readoutX = pixelBounds(node->bounds).x + dial->style.size +
                        std::round(kDialTextPadding * dial->style.spacingScale) +
                        std::round(kDialTextGap * dial->style.spacingScale);
                    const bool overReadout = dial->valueLabel.prepared && x >= readoutX;
                    if (!middle && !overReadout && event.button.clicks >= 2 && dial->style.hasDefaultValue) {
                        finishDialEdit(false);
                        updateDialValue(*dial, dial->style.defaultValue);
                        pointerPressed.clear();
                        pointerButton = 0;
                    } else if (middle) {
                        finishDialEdit(false);
                        beginScrub(x, y, std::clamp(dial->value, dial->minValue, dial->maxValue));
                    } else {
                        scrubLast = {x, y};
                    }
                } else if (const auto* seg = std::get_if<SegmentedControlData>(&node->content)) {
                    const int idx = segmentIndexAt(*seg, pixelBounds(node->bounds), x);
                    if (idx >= 0 && idx != seg->selectedIndex) {
                        const auto onSelect = seg->onSelect;
                        onSelect(idx);
                    }
                } else if (integerField) {
                    // Wait for movement before choosing between editing and a left-button scrub.
                    if (middle) beginIntegerScrub(*field, x, y);
                    else scrubLast = {x, y};
                } else if (field) {
                    placeTextCaret(*field, pixelBounds(node->bounds), x, event.button.clicks >= 2);
                }
            }
            redraw = true;
        } else if (motion && !pointerPressed.empty()) {
            if (auto* node = findInteractive(focusables, pointerPressed)) {
                if (const auto* button = std::get_if<ButtonData>(&node->content); button && button->style.onReorder) {
                    reorderPoint = {x, y};
                    redraw = true;
                    return;
                }
                const bool fine = shiftHeld();
                if (const auto* viewport = std::get_if<ViewportData>(&node->content); viewport && viewport->style.onPointer && pointerButton == SDL_BUTTON_LEFT) {
                    const auto b = pixelBounds(node->bounds);
                    const float u = b.w > 0.0f ? std::clamp((x - b.x) / b.w, 0.0f, 1.0f) : 0.0f;
                    const float v = b.h > 0.0f ? std::clamp((y - b.y) / b.h, 0.0f, 1.0f) : 0.0f;
                    const auto onPointer = viewport->style.onPointer;
                    onPointer(u, v, 1);
                    redraw = true;
                } else if (const auto* viewport = std::get_if<ViewportData>(&node->content); viewport && viewport->style.onScroll) {
                    const float dx = x - scrubLast.x;
                    const float dy = scrubLast.y - y;
                    scrubLast = {x, y};
                    if (dx != 0.0f || dy != 0.0f) {
                        const float scale = (fine ? 0.2f : 1.0f) / 4.0f;
                        const auto onScroll = viewport->style.onScroll;
                        onScroll(dx * scale, dy * scale);
                        redraw = true;
                    }
                } else if (const auto* slider = std::get_if<SliderData>(&node->content)) {
                    updateSliderValue(*slider, sliderValueFromX(*slider, pixelBounds(node->bounds), x));
                } else if (const auto* dial = std::get_if<DialData>(&node->content)) {
                    float delta = 0.0f;
                    if (scrubbing) {
                        delta = scrubDelta(event.motion, pointerButton == SDL_BUTTON_MIDDLE);
                    } else {
                        constexpr float dragThreshold = 3.0f;
                        delta = scrubLast.y - y;
                        if (std::max(std::abs(x - scrubLast.x), std::abs(delta)) < dragThreshold) return;
                        finishDialEdit(false);
                        beginScrub(x, y, std::clamp(dial->value, dial->minValue, dial->maxValue));
                    }
                    const float scale = (dial->maxValue - dial->minValue) / dial->style.dragSensitivity *
                                        (fine ? dial->style.fineMultiplier : 1.0f);
                    scrubValue = std::clamp(scrubValue + delta * scale,
                                            static_cast<double>(dial->minValue), static_cast<double>(dial->maxValue));
                    const float next = quantizeSlider(static_cast<float>(scrubValue), dial->minValue,
                                                      dial->maxValue, dial->style.step);
                    if (scrubPublishedValue != next) {
                        scrubPublishedValue = next;
                        const auto onChange = dial->onValueChange;
                        onChange(next);
                    }
                } else if (const auto* field = std::get_if<TextFieldData>(&node->content)) {
                    if (field->integerRange) {
                        if (scrubbing) {
                            scrubInteger(*field, scrubDelta(event.motion, true), fine);
                        } else {
                            constexpr float dragThreshold = 3.0f;
                            const float dx = x - scrubLast.x;
                            const float dy = scrubLast.y - y;
                            const float delta = std::abs(dx) > std::abs(dy) ? dx : dy;
                            if (std::abs(delta) >= dragThreshold) {
                                beginIntegerScrub(*field, x, y);
                                scrubInteger(*field, delta, fine);
                                redraw = true;
                            }
                        }
                        return;
                    }
                    auto& edit = textEdits[field->id];
                    const auto bounds = pixelBounds(node->bounds);
                    const float localX = x - (bounds.x + static_cast<float>(field->style.horizontalPadding)) + edit.scrollX;
                    const auto pos = hitTestText(field->font, field->text.value, localX);
                    if (edit.caret != pos) {
                        edit.caret = pos;
                        redraw = true;
                    }
                }
            }
        } else if (event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
            if (event.button.button != pointerButton) return;
            const bool wasScrub = scrubCursorHidden;
            releaseScrubCursor();
            pointerButton = 0;
            const auto pressed = std::exchange(pointerPressed, {});
            redraw = redraw || !pressed.empty();
            if (event.button.button != SDL_BUTTON_LEFT || wasScrub || pressed.empty()) return;
            if (const auto* node = findInteractive(focusables, pressed)) {
                if (const auto* viewport = std::get_if<ViewportData>(&node->content); viewport && viewport->style.onPointer) {
                    const auto b = pixelBounds(node->bounds);
                    const float u = b.w > 0.0f ? std::clamp((x - b.x) / b.w, 0.0f, 1.0f) : 0.0f;
                    const float v = b.h > 0.0f ? std::clamp((y - b.y) / b.h, 0.0f, 1.0f) : 0.0f;
                    const auto onPointer = viewport->style.onPointer;
                    onPointer(u, v, 2);
                    return;
                }
                if (const auto* button = std::get_if<ButtonData>(&node->content); button && button->style.onReorder) {
                    const auto target = reorderTarget(*button, {x, y});
                    if (target != pressed) {
                        auto commit = button->style.onReorder;
                        commit(target);
                    }
                    return;
                }
            }
            if (pressed != hit) return;
            if (const auto* node = findInteractive(focusables, hit)) {
                if (const auto* dial = std::get_if<DialData>(&node->content)) {
                    const auto b = pixelBounds(node->bounds);
                    const float readoutX = b.x + static_cast<float>(dial->style.size) +
                        std::round(kDialTextPadding * dial->style.spacingScale) +
                        std::round(kDialTextGap * dial->style.spacingScale);
                    const bool overReadout = dial->valueLabel.prepared && x >= readoutX;
                    if (dial->style.clickToggle && !overReadout) {
                        const float offThresh = dial->minValue + (dial->maxValue - dial->minValue) * 0.005f;
                        if (dial->value > offThresh) {
                            dialToggleMemory[dial->id] = dial->value;
                            updateDialValue(*dial, dial->minValue);
                        } else {
                            auto it = dialToggleMemory.find(dial->id);
                            const float restored = (it != dialToggleMemory.end() && it->second > offThresh)
                                ? it->second
                                : std::clamp(dial->style.clickToggleRestore, dial->minValue, dial->maxValue);
                            updateDialValue(*dial, restored);
                        }
                        return;
                    }
                    startDialEdit(*dial);
                    return;
                }
                if (const auto* field = std::get_if<TextFieldData>(&node->content); field && field->integerRange) {
                    placeTextCaret(*field, pixelBounds(node->bounds), x, focused != hit || event.button.clicks >= 2);
                    setFocus(hit);
                    return;
                }
            }
            activate(hit);
        }
    }

#ifdef _WIN32
    void dispatchEditorEvents()
    {
        {
            // Let SDL maintain input state and release event storage without dispatching Win32 messages.
            ScopedHint messageLoop(SDL_HINT_WINDOWS_ENABLE_MESSAGELOOP, "0");
            SDL_PumpEvents();
        }

        struct QueuedEvent {
            SDL_Event event;
            std::string text;
        };
        struct Batch {
            SDL_Window* window;
            std::vector<QueuedEvent> events;
            std::exception_ptr error;

            static bool SDLCALL collect(void* data, SDL_Event* event) noexcept
            {
                auto& batch = *static_cast<Batch*>(data);
                if (batch.error || SDL_GetWindowFromEvent(event) != batch.window) return true;
                try {
                    const char* text = event->type == SDL_EVENT_TEXT_INPUT ? event->text.text : nullptr;
                    batch.events.push_back({*event, text ? text : ""});
                    return false;
                } catch (...) {
                    batch.error = std::current_exception();
                    return true;
                }
            }
        } batch{window.get(), {}, {}};

        // SDL holds the queue lock during filtering. Run widget callbacks only after it releases the lock.
        SDL_FilterEvents(Batch::collect, &batch);
        if (!batch.error) nativeEditor.clearQueuedText();
        for (auto& queued : batch.events) {
            if (queued.event.type == SDL_EVENT_TEXT_INPUT) queued.event.text.text = queued.text.c_str();
            handleEvent(queued.event);
        }
        if (batch.error) std::rethrow_exception(batch.error);
    }
#endif

    void update()
    {
        if (renderError) std::rethrow_exception(renderError);
        if (!open || updating) return;
        // Some backends can emit expose events while presenting or inside the native resize loop.
        struct UpdateScope {
            bool& active;
            explicit UpdateScope(bool& updating) : active(updating) { active = true; }
            ~UpdateScope() { active = false; }
        } scope(updating);

#ifdef _WIN32
        if (embedded) {
            dispatchEditorEvents();
            if (!open) return;
        }
#endif
        refreshSize();
        if (!deferBitmapBuilds) {
            lastExposeFrame = 0;
            if (needsBitmapRefine) redraw = true;
        }
        if (contentDirty || std::any_of(dependencies.begin(), dependencies.end(), [](const auto& dependency) {
                return dependency.version != dependency.revision->version;
            })) {
            recompose();
        }
        if (redraw) draw(drawableSize.get());
    }

    void close()
    {
        if (!open) return;
        releaseScrubCursor();
        restoreHoverCursor();
        open = false;
        check(SDL_HideWindow(window.get()), "SDL_HideWindow");
    }

#ifdef _WIN32
    Win32Editor nativeEditor;
#endif
    const bool embedded;
    SdlRuntime runtime;
    WindowOptions options;
    std::unique_ptr<SDL_Window, SdlWindowDeleter> window;
    Resource<SDL_Cursor, SDL_DestroyCursor> scrubHoverCursor;
    Resource<SDL_Cursor, SDL_DestroyCursor> scrollHoverCursor;
    Resource<SDL_Cursor, SDL_DestroyCursor> ewHoverCursor;
    Resource<SDL_Renderer, SDL_DestroyRenderer> renderer;
    std::map<FontKey, Typeface> fonts;
    Resource<TTF_TextEngine, TTF_DestroyRendererTextEngine> textEngine;
    std::map<std::tuple<std::string, FontKey, Uint8, Uint8, Uint8, Uint8, std::uint64_t>,
             std::weak_ptr<const PreparedText>> labels;
    std::vector<CachedIcon> icons;
    std::vector<CachedBitmap> bitmaps;
    std::map<int, SvgTexture> dialShadows;
    std::map<std::string, float> dialToggleMemory;
    std::vector<Node> nodes;
    std::vector<Node*> focusables;
    DialogData* activeDialog = nullptr;
    std::vector<Node*> activeDialogFocusables;
    std::vector<detail::Dependency> dependencies;
    Content content;
    MutableState<WindowSize> drawableSize{WindowSize{}};
    std::map<std::string, TextEditState> textEdits;
    std::optional<TextFieldData> dialEditor;
    std::map<std::string, float> textAreaScrollY;
    std::string hovered;
    int hoveredSegment = -1;
    std::string focused;
    std::string pointerPressed;
    SDL_FPoint reorderPoint{};

    std::string reorderTarget(const ButtonData& source, SDL_FPoint point) const
    {
        std::string target = source.id;
        float distance = 1e9f;
        for (const auto* node : focusables) {
            const auto* button = std::get_if<ButtonData>(&node->content);
            if (!button || !button->style.onReorder || button->style.reorderGroup != source.style.reorderGroup) continue;
            const auto rect = button->style.reorderBounds ? button->style.reorderBounds() : node->bounds;
            const float dx = point.x - std::clamp(point.x, rect.x, rect.x + rect.w);
            const float dy = point.y - std::clamp(point.y, rect.y, rect.y + rect.h);
            const float d = dx * dx + dy * dy;
            if (d < distance) {
                distance = d;
                target = button->id;
            }
        }
        return target;
    }
    Uint8 pointerButton = 0;
    SDL_FPoint scrubLast{};
    double scrubValue = 0.0;
    double scrubPublishedValue = 0.0;
    float scrubGrabWindowX = 0.0f;
    float scrubGrabWindowY = 0.0f;
    bool scrubCursorHidden = false;
    bool scrubRelativeMode = false;
    bool scrubMouseCaptured = false;
    bool hasPresentedFrame = false;
    void* vkGraphicsQueue = nullptr;
    int (SDLCALL *vkQueueWaitIdleFn)(void*) = nullptr;
    std::exception_ptr renderError;
    Uint64 lastFrameStart = 0;
    Uint64 lastExposeFrame = 0;
    SDL_WindowID windowId = 0;
    bool open = true;
    bool contentDirty = true;
    bool layoutDirty = true;
    bool redraw = true;
    bool updating = false;
    bool deferBitmapBuilds = false;
    bool needsBitmapRefine = false;
    bool textInputActive = false;
};

Window::Window(const WindowOptions& options) : impl_(std::make_unique<Impl>(options)) {}
#ifdef _WIN32
Window::Window(const WindowOptions& options, void* parentHwnd)
{
    if (!parentHwnd) throw std::invalid_argument("An editor parent HWND is required.");
    impl_ = std::make_unique<Impl>(options, parentHwnd);
}
#endif
Window::~Window() = default;

void Window::setContent(Content content)
{
    impl_->content = std::move(content);
    impl_->contentDirty = true;
}

SDL_WindowID Window::id() const { return impl_->windowId; }
SDL_Renderer* Window::renderer() const { return impl_->renderer.get(); }
WindowSize Window::size() const { return impl_->drawableSize.get(); }
void Window::resize(int width, int height)
{
    if (width <= 0 || height <= 0) throw std::invalid_argument("Window dimensions must be positive.");
#ifdef _WIN32
    if (impl_->embedded) {
        if (!SetWindowPos(impl_->nativeEditor.hwnd(), nullptr, 0, 0, width, height,
                          SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE)) {
            throw std::runtime_error("Could not resize the Layerlive editor child window.");
        }
    } else
#endif
    {
        check(SDL_SetWindowSize(impl_->window.get(), width, height), "SDL_SetWindowSize");
    }
    impl_->refreshSize();
}
void Window::requestRedraw() { impl_->redraw = true; }
bool Window::isOpen() const { return impl_->open; }
bool Window::wantsTextInput() const { return impl_->isTextFieldFocused(); }
void Window::close() { impl_->close(); }
void Window::handleEvent(const SDL_Event& event) { impl_->handleEvent(event); }
void Window::update() { impl_->update(); }

void Window::run(const std::function<void(const SDL_Event&)>& onEvent,
                 const std::function<void()>& onFrame)
{
    if (impl_->embedded) throw std::logic_error("Use update() from the host UI loop for an embedded editor.");
    const auto dispatch = [&](const SDL_Event& event) {
        const bool cancelDialEdit = impl_->dialEditor && event.type == SDL_EVENT_KEY_DOWN &&
            event.key.key == SDLK_ESCAPE && event.key.windowID == id();
        handleEvent(event);
        if (isOpen() && onEvent && !cancelDialEdit) onEvent(event);
    };
    update();
    while (isOpen()) {
        if (onFrame) {
            SDL_Event event;
            while (isOpen() && SDL_PollEvent(&event)) {
                dispatch(event);
            }
            if (!isOpen()) break;
            onFrame();
            update();
        } else {
            SDL_Event event;
            check(SDL_WaitEvent(&event), "SDL_WaitEvent");
            dispatch(event);
            while (isOpen() && isCoalescableEvent(event.type)) {
                SDL_Event next;
                if (!SDL_PollEvent(&next)) break;
                event = next;
                dispatch(event);
            }
            update();
        }
    }
}

} // namespace layerlive::ui
