// The debug view's design. See debug_view.h.

#define IMGUI_DEFINE_MATH_OPERATORS
#include "ui/debug_view.h"
#include "ui/kit.h"

#include <imgui_internal.h>

#include <algorithm>
#include <cfloat>
#include <cmath>

namespace debug_view
{
namespace
{
using namespace kit;

// The design's sizes at 100%.
constexpr float kText = 15;
constexpr float kLine = 18;   // from one line to the next
constexpr float kGap = 12;    // between the names and the values
constexpr float kMargin = 16; // from the sides of the game

// The lines have to read over any picture, so they are light with a dark line around them, whatever the menu's theme.
constexpr ImU32 kName = IM_COL32(204, 206, 218, 255);
constexpr ImU32 kValue = IM_COL32_WHITE;
constexpr ImU32 kCaution = Color(theme::kWarning);
constexpr ImU32 kOutline = IM_COL32_BLACK;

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

// The width of the values' column, which only grows while the same lines show at the same size. The view is placed by
// its right edge, so a column that followed its numbers would move every line as they get longer and shorter.
float valuesWidth = 0;
ImGuiID valuesFor = 0;
} // namespace

void Draw(const Model& model, float windowScale)
{
    if (model.metrics.empty())
        return;
    const float saved = kit::scale;
    kit::scale = windowScale;
    PushSize(kText, true);
    const Pen pen = PenFor(ImGui::GetForegroundDrawList());

    float names = 0, values = 0;
    ImGuiID shown = ImHashData(&windowScale, sizeof(windowScale));
    for (const Metric& metric : model.metrics)
    {
        names = std::max(names, Width(pen, metric.name));
        values = std::max(values, Width(pen, metric.value));
        shown = ImHashStr(metric.name.c_str(), 0, shown);
    }
    if (shown != valuesFor)
        valuesWidth = 0;
    valuesFor = shown;
    valuesWidth = values = std::max(std::ceil(values), valuesWidth);
    names = std::ceil(names + S(kGap));

    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float width = names + values;
    const ImVec2 min(std::round(display.x - S(kMargin) - width), std::round(S(kMargin)));
    const float inset = std::round((S(kLine) - ImGui::GetFontSize()) / 2);
    for (size_t i = 0; i < model.metrics.size(); ++i)
    {
        const Metric& metric = model.metrics[i];
        const float y = min.y + std::round(S(kLine) * static_cast<float>(i)) + inset;
        Write(pen, ImVec2(min.x, y), metric.name, kName);
        Write(pen, ImVec2(min.x + names, y), metric.value, metric.caution ? kCaution : kValue);
    }
    ImGui::PopFont();
    kit::scale = saved;
}
} // namespace debug_view
