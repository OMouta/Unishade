// The debug view's design. See debug_view.h.

#define IMGUI_DEFINE_MATH_OPERATORS
#include "ui/debug_view.h"
#include "ui/kit.h"

#include <imgui_internal.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <initializer_list>
#include <optional>

namespace debug_view
{
namespace
{
using namespace kit;

// The design's sizes at 100%.
constexpr float kText = 15;
constexpr float kLine = 18;   // from one line to the next
constexpr float kGap = 12;    // between the names and the values
constexpr float kMargin = 8;  // from the sides of the game
constexpr float kGrab = 12;   // over the lines, where the bar that moves the view goes
constexpr float kPad = 8;     // around the lines otherwise
constexpr float kCorner = 14; // the corner that sizes the view

// The lines have to read over any picture, so they are light with a dark line around them, whatever the menu's theme.
constexpr ImU32 kName = IM_COL32(204, 206, 218, 255);
constexpr ImU32 kValue = IM_COL32_WHITE;
constexpr ImU32 kCaution = Color(theme::kWarning);
constexpr ImU32 kOutline = IM_COL32_BLACK;

// What the view keeps between frames.
struct State
{
    // The width of the values' column, which only grows while the same lines show at the same size. A view at the
    // game's right side is placed by its right edge, so a column that followed its numbers would move every line as
    // they get longer and shorter.
    float values = 0;
    ImGuiID valuesFor = 0;
    // The size while the corner is dragged, before the host has it.
    int size = 100;
    bool sizing = false;
    int sizeFrom = 100;
    float sizeAt = 0;
    float sizeAnchor = 0;
    bool moving = false;
    ImVec2 moveOffset;
};
State state;

// What the current font writes with: the width of its widest digit, which every digit gets, so a number is as wide
// whatever its digits are and what follows it stays where it is, and how far the dark line reaches around the text.
struct Pen
{
    ImDrawList* draw = nullptr;
    float digit = 0;
    float outline = 1;
};

float Measured(const char* begin, const char* end)
{
    return ImGui::GetFont()->CalcTextSizeA(ImGui::GetFontSize(), FLT_MAX, 0, begin, end).x;
}

Pen PenFor(ImDrawList* draw)
{
    Pen pen{ draw, 0, std::max(1.0f, std::round(ImGui::GetFontSize() / 15)) };
    for (char digit = '0'; digit <= '9'; ++digit)
        pen.digit = std::max(pen.digit, Measured(&digit, &digit + 1));
    pen.digit = std::ceil(pen.digit);
    return pen;
}

bool IsDigit(char c)
{
    return c >= '0' && c <= '9';
}

// Calls each with every part of the text and how far from its start the part is drawn: a digit in the middle of its
// room, or what is between two digits with the font's own spacing. Returns the text's width.
template <typename Each>
float Walk(const Pen& pen, const std::string& text, Each&& each)
{
    float x = 0;
    const char* const end = text.c_str() + text.size();
    for (const char* at = text.c_str(); at < end;)
    {
        const bool digit = IsDigit(*at);
        const char* next = at + 1;
        while (!digit && next < end && !IsDigit(*next))
            ++next;
        const float own = Measured(at, next);
        const float width = digit ? pen.digit : own;
        each(at, next, x + std::round((width - own) / 2));
        x += width;
        at = next;
    }
    return x;
}

float Width(const Pen& pen, const std::string& text)
{
    return Walk(pen, text, [](const char*, const char*, float) {});
}

void Write(const Pen& pen, ImVec2 at, const std::string& text, ImU32 color)
{
    // The whole dark line first, so no letter's line lies over the letter before it.
    static constexpr ImVec2 kAround[] = { { -1, -1 }, { 0, -1 }, { 1, -1 }, { -1, 0 }, { 1, 0 }, { -1, 1 }, { 0, 1 }, { 1, 1 } };
    Walk(pen, text, [&](const char* begin, const char* end, float x) {
        for (const ImVec2& offset : kAround)
            pen.draw->AddText(at + ImVec2(x, 0) + offset * pen.outline, kOutline, begin, end);
    });
    Walk(pen, text, [&](const char* begin, const char* end, float x) { pen.draw->AddText(at + ImVec2(x, 0), color, begin, end); });
}

// A tip at the menu's size, whatever the view's is.
void Hint(const char* text, float windowScale)
{
    const float size = kit::scale;
    kit::scale = windowScale;
    spectrum::Tip(text);
    kit::scale = size;
}

// What the view shows while the menu is open, in its own window from min to max: a line around it, the bar along its
// top that moves it and the corner that sizes it. lowest and highest are as far as its top left corner goes on the game.
void Edit(const Model& model, Host& host, const Pen& pen, ImVec2 min, ImVec2 max, ImVec2 lowest, ImVec2 highest, float windowScale)
{
    const ImGuiIO& io = ImGui::GetIO();
    ImDrawList* draw = pen.draw;
    const float thin = pen.outline, thick = pen.outline * 3;
    draw->AddRect(min + ImVec2(0.5f, 0.5f), max - ImVec2(0.5f, 0.5f), spectrum::Alpha(kOutline, 0.4f), S(5), 0, thick);
    draw->AddRect(min + ImVec2(0.5f, 0.5f), max - ImVec2(0.5f, 0.5f), spectrum::Alpha(kValue, 0.5f), S(5), 0, thin);

    ImGui::SetCursorScreenPos(min);
    ImGui::InvisibleButton("move", ImVec2(max.x - min.x, S(kGrab)));
    const bool grabbed = ImGui::IsItemHovered() || state.moving;
    if (ImGui::IsItemActivated())
    {
        state.moving = true;
        state.moveOffset = io.MousePos - min;
    }
    if (grabbed)
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    if (state.moving && ImGui::IsItemDeactivated())
    {
        state.moving = false;
        // Let go at the game's right side or its bottom, it is kept there, whatever its size is later.
        host.Place(min.x >= highest.x - 0.5f ? 1.0f : min.x <= lowest.x + 0.5f ? 0.0f : min.x / io.DisplaySize.x,
                   min.y >= highest.y - 0.5f ? 1.0f : min.y <= lowest.y + 0.5f ? 0.0f : min.y / io.DisplaySize.y);
    }
    Hint("Drag to move", windowScale);
    const ImVec2 middle(std::round((min.x + max.x) / 2), min.y + std::round(S(kGrab) / 2) + thin);
    const ImVec2 half(S(16), S(1.5f)), around(thin, thin);
    draw->AddRectFilled(middle - half - around, middle + half + around, kOutline, half.y + thin);
    draw->AddRectFilled(middle - half, middle + half, grabbed ? kValue : kName, half.y);

    // The corner stays under the mouse while the view grows from its other side. A view kept at the game's right side
    // grows to the left, so its corner is the left one.
    const bool mirrored = model.x >= 1;
    const float box = S(kCorner);
    ImGui::SetCursorScreenPos(ImVec2(mirrored ? min.x : max.x - box, max.y - box));
    ImGui::InvisibleButton("size", ImVec2(box, box));
    const bool held = ImGui::IsItemActive(), cornered = held || ImGui::IsItemHovered();
    if (cornered)
        ImGui::SetMouseCursor(mirrored ? ImGuiMouseCursor_ResizeNESW : ImGuiMouseCursor_ResizeNWSE);
    if (ImGui::IsItemActivated())
    {
        state.sizing = true;
        state.sizeFrom = state.size;
        state.sizeAt = io.MousePos.x;
        state.sizeAnchor = mirrored ? max.x : min.x;
    }
    if (state.sizing && held)
    {
        const float from = state.sizeAt - state.sizeAnchor;
        if (std::abs(from) > 1)
            state.size = std::clamp(static_cast<int>(std::lround(static_cast<float>(state.sizeFrom) * (io.MousePos.x - state.sizeAnchor) / from)),
                                    kSmallestSize, kLargestSize);
    }
    if (state.sizing && ImGui::IsItemDeactivated())
    {
        state.sizing = false;
        host.SetSize(state.size);
    }
    Hint("Drag to make the text bigger or smaller", windowScale);
    // Two strokes across the corner, as a window's own has.
    const float edge = mirrored ? min.x : max.x, inward = mirrored ? 1.0f : -1.0f;
    for (const float reach : { S(6.5f), S(11) })
    {
        const ImVec2 from(edge + inward * reach, max.y - S(3)), to(edge + inward * S(3), max.y - reach);
        draw->AddLine(from, to, kOutline, thick);
        draw->AddLine(from, to, cornered ? kValue : kName, thin);
    }
}
} // namespace

void Draw(const Model& model, Host& host, float windowScale)
{
    if (model.metrics.empty())
        return;
    const ImGuiIO& io = ImGui::GetIO();
    // The menu takes what was being dragged with it when it closes.
    if (!model.editing)
        state.moving = state.sizing = false;
    if (!state.sizing)
        state.size = std::clamp(model.size, kSmallestSize, kLargestSize);
    const float saved = kit::scale;
    kit::scale = windowScale * static_cast<float>(state.size) / 100;
    PushSize(kText, true);
    Pen pen = PenFor(ImGui::GetForegroundDrawList());

    float names = 0, values = 0;
    ImGuiID shown = ImHashData(&kit::scale, sizeof(kit::scale));
    for (const Metric& metric : model.metrics)
    {
        names = std::max(names, Width(pen, metric.name));
        values = std::max(values, Width(pen, metric.value));
        shown = ImHashStr(metric.name.c_str(), 0, shown);
    }
    if (shown != state.valuesFor)
        state.values = 0;
    state.valuesFor = shown;
    state.values = values = std::max(std::ceil(values), state.values);
    names = std::ceil(names + S(kGap));

    // Where it was left, or where the mouse has it, and from there as far over as keeps all of it on the game.
    const ImVec2 size(std::round(S(kPad) * 2 + names + values), std::round(S(kGrab) + S(kLine) * static_cast<float>(model.metrics.size()) + S(kPad)));
    const float margin = std::round(kMargin * windowScale);
    const ImVec2 lowest(margin, margin);
    const ImVec2 highest(std::max(io.DisplaySize.x - size.x - margin, margin), std::max(io.DisplaySize.y - size.y - margin, margin));
    const ImVec2 wanted = state.moving ? io.MousePos - state.moveOffset : ImVec2(model.x, model.y) * io.DisplaySize;
    const ImVec2 min(std::round(std::clamp(wanted.x, lowest.x, highest.x)), std::round(std::clamp(wanted.y, lowest.y, highest.y)));

    // With the menu open the view is a window, so the mouse finds it and the menu's own windows can lie over it.
    std::optional<ImGuiStyle> style;
    if (model.editing)
    {
        // Its tips look as the menu's do.
        style = ImGui::GetStyle();
        kit::scale = windowScale;
        spectrum::ApplyStyle(ImGui::GetStyle());
        kit::scale = windowScale * static_cast<float>(state.size) / 100;
        ImGui::SetNextWindowPos(min);
        ImGui::SetNextWindowSize(size);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin("##debug view", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
        ImGui::PopStyleVar();
        pen.draw = ImGui::GetWindowDrawList();
        Edit(model, host, pen, min, min + size, lowest, highest, windowScale);
    }

    const ImVec2 origin = min + ImVec2(S(kPad), S(kGrab));
    const float inset = std::round((S(kLine) - ImGui::GetFontSize()) / 2);
    for (size_t i = 0; i < model.metrics.size(); ++i)
    {
        const Metric& metric = model.metrics[i];
        const ImVec2 at(std::round(origin.x), std::round(origin.y + S(kLine) * static_cast<float>(i)) + inset);
        Write(pen, at, metric.name, kName);
        Write(pen, at + ImVec2(names, 0), metric.value, metric.caution ? kCaution : kValue);
    }
    if (model.editing)
    {
        ImGui::End();
        ImGui::GetStyle() = *style;
    }
    ImGui::PopFont();
    kit::scale = saved;
}
} // namespace debug_view
