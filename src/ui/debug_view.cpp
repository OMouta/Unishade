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
#include <string_view>
#include <utility>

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
constexpr float kGutter = 16; // before the lines, where each line's dot goes
constexpr float kPad = 12;    // around the lines otherwise
constexpr float kCorner = 14; // the corner that sizes the view
constexpr float kWords = 4;   // between the lines and the words under them, which are pressed
// How much of a hidden line shows while the menu is open.
constexpr float kHidden = 0.5f;
// A graph is this many lines high.
constexpr float kGraphLines = 2;
constexpr char kCopy[] = "Copy";
constexpr char kSave[] = "Save CSV";
constexpr float kWordGap = 14; // between the two

// The lines have to read over any picture, so they are light with a dark line around them, whatever the menu's theme.
// The names are greyer than the values, so a look down the view finds the numbers.
constexpr ImU32 kName = IM_COL32(166, 172, 194, 255);
constexpr ImU32 kValue = IM_COL32_WHITE;
constexpr ImU32 kCaution = Color(theme::kWarning);
constexpr ImU32 kBad = Color(theme::kError);
constexpr ImU32 kOutline = IM_COL32_BLACK;
// What is behind the lines: dark enough to set the view apart from the game and faint enough to see the game through.
// Every other metric has a lighter band across it, which tells a line from the next and keeps a metric's rows together.
constexpr ImU32 kBacking = IM_COL32(0, 0, 0, 115);
constexpr ImU32 kBand = IM_COL32(255, 255, 255, 20);
constexpr float kRounding = 5;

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
    // The line pressed, by its metric, which is dragged once the mouse has moved far enough, and the order the lines
    // that show have while it is.
    std::string held;
    float heldAt = 0;
    float heldOffset = 0;
    bool dragging = false;
    std::vector<std::string> order;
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

void Write(const Pen& pen, ImVec2 at, const std::string& text, ImU32 color, float alpha = 1)
{
    // The whole dark line first, so no letter's line lies over the letter before it.
    static constexpr ImVec2 kAround[] = { { -1, -1 }, { 0, -1 }, { 1, -1 }, { -1, 0 }, { 1, 0 }, { -1, 1 }, { 0, 1 }, { 1, 1 } };
    // Eight copies lie over each other, so each is fainter than the line they make.
    const ImU32 dark = spectrum::Alpha(kOutline, alpha * alpha * alpha);
    Walk(pen, text, [&](const char* begin, const char* end, float x) {
        for (const ImVec2& offset : kAround)
            pen.draw->AddText(at + ImVec2(x, 0) + offset * pen.outline, dark, begin, end);
    });
    const ImU32 light = spectrum::Alpha(color, alpha);
    Walk(pen, text, [&](const char* begin, const char* end, float x) { pen.draw->AddText(at + ImVec2(x, 0), light, begin, end); });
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
    draw->AddRect(min + ImVec2(0.5f, 0.5f), max - ImVec2(0.5f, 0.5f), spectrum::Alpha(kOutline, 0.4f), S(kRounding), 0, thick);
    draw->AddRect(min + ImVec2(0.5f, 0.5f), max - ImVec2(0.5f, 0.5f), spectrum::Alpha(kValue, 0.5f), S(kRounding), 0, thin);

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

// A metric's place among the lines, and whether it shows.
struct Entry
{
    size_t metric = 0; // in Model::metrics
    bool shown = true;
};

// The metrics in the order Model::lines keeps them, each shown or hidden as it says. The ones it leaves out, as it does
// a metric that is new, come after them in their own order, shown or hidden as they start.
std::vector<Entry> Arrange(const Model& model)
{
    std::vector<Entry> entries;
    std::vector<bool> placed(model.metrics.size());
    for (size_t at = 0; at < model.lines.size();)
    {
        const size_t end = std::min(model.lines.find(',', at), model.lines.size());
        const bool hidden = model.lines[at] == '-';
        const std::string_view id = std::string_view(model.lines).substr(at + hidden, end - at - hidden);
        at = end + 1;
        for (size_t i = 0; i < model.metrics.size(); ++i)
            if (!placed[i] && model.metrics[i].id == id)
            {
                placed[i] = true;
                entries.push_back({ i, !hidden });
                break;
            }
    }
    for (size_t i = 0; i < model.metrics.size(); ++i)
        if (!placed[i])
            entries.push_back({ i, model.metrics[i].shown });
    return entries;
}

// What Model::lines is for the entries.
std::string Lines(const Model& model, const std::vector<Entry>& entries)
{
    std::string lines;
    for (const Entry& entry : entries)
        lines += (lines.empty() ? "" : ",") + std::string(entry.shown ? "" : "-") + model.metrics[entry.metric].id;
    return lines;
}

// The entries with one of them shown or hidden.
std::string Toggled(const Model& model, std::vector<Entry> entries, size_t metric, bool shown)
{
    for (Entry& entry : entries)
        if (entry.metric == metric)
            entry.shown = shown;
    return Lines(model, entries);
}

float BarWidth(const Graph& graph)
{
    return std::max(std::round(S(graph.width)), 1.0f);
}

// A graph from min, this high. The bars stand side by side with one dark line around all of them, which is how they
// read over any picture through the faint backing.
void Plot(const Pen& pen, const Graph& graph, ImVec2 min, float height)
{
    const float bar = BarWidth(graph), base = min.y + height, right = min.x + bar * static_cast<float>(graph.room);
    const size_t count = std::min(graph.bars.size(), graph.room);
    const Graph::Bar* const bars = graph.bars.data() + (graph.bars.size() - count);
    float top = std::max(graph.least, FLT_MIN);
    for (size_t i = 0; i < count; ++i)
        top = std::max({ top, bars[i].value, graph.lined ? bars[i].line : 0.0f });
    const auto x = [&](size_t i) { return right - bar * static_cast<float>(count - i); };
    // A value of nothing still has a bar, a pixel high.
    const auto y = [&](float value) { return base - std::max(std::round(height * std::max(value, 0.0f) / top), 1.0f); };
    const ImVec2 around(pen.outline, pen.outline);
    for (size_t i = 0; i < count; ++i)
        pen.draw->AddRectFilled(ImVec2(x(i), y(bars[i].value)) - around, ImVec2(x(i) + bar, base) + around, kOutline);
    for (size_t i = 0; i < count; ++i)
        pen.draw->AddRectFilled(ImVec2(x(i), y(bars[i].value)), ImVec2(x(i) + bar, base), bars[i].tone == 0 ? kName : bars[i].tone == 1 ? kCaution : kBad);
    if (!graph.lined || count < 2)
        return;
    std::vector<ImVec2> points;
    for (size_t i = 0; i < count; ++i)
        points.emplace_back(x(i) + bar / 2, y(bars[i].line));
    pen.draw->AddPolyline(points.data(), static_cast<int>(points.size()), kOutline, ImDrawFlags_None, pen.outline * 3);
    pen.draw->AddPolyline(points.data(), static_cast<int>(points.size()), kValue, ImDrawFlags_None, pen.outline);
}

// A word that is pressed, written as the lines are and underlined to tell it from them. Returns true when clicked.
bool Word(const Pen& pen, const char* label, ImVec2 at, float line, float inset, const char* tip, float windowScale)
{
    const float width = std::ceil(Width(pen, label));
    ImGui::SetCursorScreenPos(at);
    const bool clicked = ImGui::InvisibleButton(label, ImVec2(width, line));
    const bool hovered = ImGui::IsItemHovered();
    if (hovered)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    Hint(tip, windowScale);
    const ImU32 color = hovered ? kValue : kName;
    const ImVec2 under(at.x, at.y + line - inset), around(pen.outline, pen.outline);
    pen.draw->AddRectFilled(under - around, under + ImVec2(width, pen.outline) + around, kOutline);
    Write(pen, at + ImVec2(0, inset), label, color);
    pen.draw->AddRectFilled(under, under + ImVec2(width, pen.outline), color);
    return clicked;
}

// The dot before a line, which shows or hides it: filled while the line shows, a ring while it is hidden.
void Dot(const Pen& pen, ImVec2 center, bool on, bool hovered)
{
    const float radius = std::max(S(3.5f), 2.5f);
    pen.draw->AddCircleFilled(center, radius + pen.outline, kOutline);
    if (on)
        pen.draw->AddCircleFilled(center, radius, hovered ? kValue : kName);
    else
        pen.draw->AddCircle(center, radius - pen.outline / 2, hovered ? kValue : kName, 0, pen.outline);
}
} // namespace

std::string Text(const Model& model)
{
    std::string text = model.about.empty() ? std::string() : model.about + "\n";
    for (const Entry& entry : Arrange(model))
    {
        const Metric& metric = model.metrics[entry.metric];
        // A graph has nothing to say in text.
        if (metric.graph)
            continue;
        if (metric.rows.empty())
            text += metric.name + ": " + metric.value + "\n";
        for (const Row& row : metric.rows)
            text += row.name + ": " + row.value + "\n";
    }
    return text;
}

void Draw(const Model& model, Host& host, float windowScale)
{
    const ImGuiIO& io = ImGui::GetIO();
    const bool editing = model.editing;
    // The menu takes what was being dragged with it when it closes.
    if (!editing)
    {
        state.moving = state.sizing = state.dragging = false;
        state.held.clear();
    }
    const std::vector<Entry> entries = Arrange(model);
    // The lines that show, from the top, and the hidden ones, which are listed under them while the menu is open.
    std::vector<size_t> shown, hidden;
    for (const Entry& entry : entries)
        (entry.shown ? shown : hidden).push_back(entry.metric);
    if (!editing)
        hidden.clear();
    if (shown.empty() && hidden.empty())
        return;
    if (!state.sizing)
        state.size = std::clamp(model.size, kSmallestSize, kLargestSize);
    const float saved = kit::scale;
    kit::scale = windowScale * static_cast<float>(state.size) / 100;
    PushSize(kText, true);
    Pen pen = PenFor(ImGui::GetForegroundDrawList());

    const float line = std::round(S(kLine));
    // A metric with rows is as high as its rows.
    const auto height = [&](size_t metric) {
        return line * (model.metrics[metric].graph ? kGraphLines : static_cast<float>(std::max<size_t>(model.metrics[metric].rows.size(), 1)));
    };
    float names = 0, values = 0, others = 0, listed = 0;
    ImGuiID lines = ImHashData(&kit::scale, sizeof(kit::scale));
    const auto measure = [&](const std::string& name, const std::string& value) {
        names = std::max(names, Width(pen, name));
        values = std::max(values, Width(pen, value));
        lines = ImHashStr(name.c_str(), 0, lines);
    };
    for (const size_t metric : shown)
    {
        if (model.metrics[metric].rows.empty())
            measure(model.metrics[metric].name, model.metrics[metric].value);
        for (const Row& row : model.metrics[metric].rows)
            measure(row.name, row.value);
        if (const std::optional<Graph>& graph = model.metrics[metric].graph)
            values = std::max(values, BarWidth(*graph) * static_cast<float>(graph->room));
        listed += height(metric);
    }
    for (const size_t metric : hidden)
        others = std::max(others, Width(pen, model.metrics[metric].name));
    if (lines != state.valuesFor)
        state.values = 0;
    state.valuesFor = lines;
    state.values = values = std::max(std::ceil(values), state.values);
    names = shown.empty() ? 0 : std::ceil(names + S(kGap));

    // Where it was left, or where the mouse has it, and from there as far over as keeps all of it on the game.
    // With the menu open the hidden lines and the words under them make it higher, and it is wide enough for them and
    // the corner beside them.
    const float copyWidth = std::ceil(Width(pen, kCopy)) + S(kWordGap);
    const float inside = editing ? std::max({ names + values, others, copyWidth + Width(pen, kSave) + S(kCorner) }) : names + values;
    const float under = editing ? line * static_cast<float>(hidden.size()) + S(kWords) + line : 0;
    const ImVec2 size(std::round(S(kGutter) + inside + S(kPad)), std::round(S(kGrab) + listed + under + S(kPad)));
    const float margin = std::round(kMargin * windowScale);
    const ImVec2 lowest(margin, margin);
    const ImVec2 highest(std::max(io.DisplaySize.x - size.x - margin, margin), std::max(io.DisplaySize.y - size.y - margin, margin));
    const ImVec2 wanted = state.moving ? io.MousePos - state.moveOffset : ImVec2(model.x, model.y) * io.DisplaySize;
    const ImVec2 min(std::round(std::clamp(wanted.x, lowest.x, highest.x)), std::round(std::clamp(wanted.y, lowest.y, highest.y)));
    const ImVec2 max = min + size;
    const ImVec2 origin(min.x + std::round(S(kGutter)), min.y + std::round(S(kGrab)));
    const float inset = std::round((line - ImGui::GetFontSize()) / 2);
    // The backing, with a band across every other metric that shows, each in its place from the top.
    const auto back = [&](const std::vector<size_t>& metrics) {
        pen.draw->AddRectFilled(min, max, kBacking, S(kRounding));
        float top = origin.y;
        for (size_t i = 0; i < metrics.size(); ++i)
        {
            if (i % 2)
                pen.draw->AddRectFilled(ImVec2(min.x, top), ImVec2(max.x, top + height(metrics[i])), kBand);
            top += height(metrics[i]);
        }
    };
    // A metric's line, its graph or its rows, from top down.
    const auto write = [&](const Metric& metric, float top) {
        const ImVec2 at(origin.x, origin.y + top + inset);
        if (metric.graph)
        {
            Write(pen, at, metric.name, kName);
            Plot(pen, *metric.graph, ImVec2(origin.x + names, origin.y + top + inset), line * kGraphLines - inset * 2);
        }
        else if (metric.rows.empty())
        {
            Write(pen, at, metric.name, kName);
            Write(pen, at + ImVec2(names, 0), metric.value, metric.caution ? kCaution : kValue);
        }
        for (size_t i = 0; i < metric.rows.size(); ++i)
        {
            Write(pen, at + ImVec2(0, line * static_cast<float>(i)), metric.rows[i].name, kName);
            Write(pen, at + ImVec2(names, line * static_cast<float>(i)), metric.rows[i].value, kValue);
        }
    };
    if (!editing)
    {
        back(shown);
        float top = 0;
        for (const size_t metric : shown)
        {
            write(model.metrics[metric], top);
            top += height(metric);
        }
        ImGui::PopFont();
        kit::scale = saved;
        return;
    }

    // With the menu open the view is a window, so the mouse finds it and the menu's own windows can lie over it. Its
    // tips look as the menu's do.
    const ImGuiStyle style = ImGui::GetStyle();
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

    // While a line is dragged, the lines are in the order the drag has given them so far, and the dragged one changes
    // places with the line next to it once its edge is halfway over that one.
    const auto id = [&](size_t metric) -> const std::string& { return model.metrics[metric].id; };
    const auto place = [&](const std::string& held) {
        return static_cast<size_t>(std::find_if(shown.begin(), shown.end(), [&](size_t metric) { return id(metric) == held; }) - shown.begin());
    };
    float dragged = 0;
    if (state.dragging)
    {
        std::vector<size_t> ordered;
        for (const std::string& kept : state.order)
            if (const size_t at = place(kept); at < shown.size())
                ordered.push_back(shown[at]);
        // The lines changed under the drag, which ends it.
        if (ordered.size() != shown.size() || place(state.held) == shown.size())
            state.dragging = false;
        else
            shown = std::move(ordered);
    }
    if (state.dragging)
    {
        size_t at = place(state.held);
        const float high = height(shown[at]);
        dragged = std::clamp(io.MousePos.y - state.heldOffset - origin.y, 0.0f, listed - high);
        for (bool moved = true; moved;)
        {
            float top = 0;
            for (size_t i = 0; i < at; ++i)
                top += height(shown[i]);
            moved = false;
            if (at + 1 < shown.size() && dragged + high > top + high + height(shown[at + 1]) / 2)
            {
                std::swap(shown[at], shown[at + 1]);
                ++at;
                moved = true;
            }
            else if (at > 0 && dragged < top - height(shown[at - 1]) / 2)
            {
                std::swap(shown[at], shown[at - 1]);
                --at;
                moved = true;
            }
        }
        state.order.clear();
        for (const size_t metric : shown)
            state.order.push_back(id(metric));
    }

    // The bands keep their places while a line is dragged over them.
    back(shown);
    Edit(model, host, pen, min, max, lowest, highest, windowScale);

    std::optional<std::string> changed;
    const float dotX = std::round((min.x + origin.x) / 2);
    float top = 0;
    for (const size_t index : shown)
    {
        const Metric& metric = model.metrics[index];
        ImGui::PushID(metric.id.c_str());
        ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + top));
        ImGui::InvisibleButton("line", ImVec2(max.x - origin.x, height(index)));
        if (ImGui::IsItemActivated())
        {
            state.held = metric.id;
            state.heldAt = io.MousePos.y;
            state.heldOffset = io.MousePos.y - (origin.y + top);
            state.dragging = false;
        }
        const bool held = ImGui::IsItemActive() && state.held == metric.id;
        if (held || ImGui::IsItemHovered())
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        // A press that does not move is no drag.
        if (held && !state.dragging && std::abs(io.MousePos.y - state.heldAt) > S(4))
        {
            state.dragging = true;
            state.order.clear();
            for (const size_t other : shown)
                state.order.push_back(id(other));
        }
        if (ImGui::IsItemDeactivated() && state.held == metric.id)
        {
            if (state.dragging)
            {
                // The lines that show take their new order, in the places the kept order has for lines that show.
                std::vector<Entry> ordered = entries;
                size_t next = 0;
                for (Entry& entry : ordered)
                    if (entry.shown)
                        entry.metric = shown[next++];
                changed = Lines(model, ordered);
            }
            state.held.clear();
            state.dragging = false;
        }
        if (!state.dragging)
            Hint("Drag to change the order", windowScale);
        ImGui::SetCursorScreenPos(ImVec2(min.x, origin.y + top));
        const bool hide = ImGui::InvisibleButton("on", ImVec2(origin.x - min.x, line));
        const bool over = ImGui::IsItemHovered();
        if (over)
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        Hint("Hide", windowScale);
        if (hide)
            changed = Toggled(model, entries, index, false);
        ImGui::PopID();
        const float at = state.dragging && state.held == metric.id ? dragged : top;
        Dot(pen, ImVec2(dotX, origin.y + at + line / 2), true, over);
        write(metric, at);
        top += height(index);
    }
    for (const size_t index : hidden)
    {
        const Metric& metric = model.metrics[index];
        ImGui::PushID(metric.id.c_str());
        ImGui::SetCursorScreenPos(ImVec2(min.x, origin.y + top));
        const bool show = ImGui::InvisibleButton("on", ImVec2(size.x, line));
        const bool over = ImGui::IsItemHovered();
        if (over)
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        Hint("Show", windowScale);
        if (show)
            changed = Toggled(model, entries, index, true);
        ImGui::PopID();
        Dot(pen, ImVec2(dotX, origin.y + top + line / 2), false, over);
        Write(pen, ImVec2(origin.x, origin.y + top + inset), metric.name, kName, kHidden);
        top += line;
    }
    const ImVec2 words(origin.x, origin.y + top + std::round(S(kWords)));
    const bool copy = Word(pen, kCopy, words, line, inset, "Copy every number as text", windowScale);
    const bool save = Word(pen, kSave, words + ImVec2(copyWidth, 0), line, inset, "Save a CSV file with a row for each frame shown lately", windowScale);
    ImGui::End();
    ImGui::GetStyle() = style;
    ImGui::PopFont();
    kit::scale = saved;
    if (changed && *changed != Lines(model, entries))
        host.SetLines(*changed);
    if (copy)
        host.Copy(Text(model));
    if (save)
        host.SaveFrames();
}
} // namespace debug_view
