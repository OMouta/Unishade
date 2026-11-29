#pragma once

// The debug view, which Show debug info draws over the game: plain lines of text, each a name and its value, with
// nothing behind them, so they take little of the game's picture. While the menu is open it can be moved and made
// bigger or smaller, its lines hidden and put in another order, its numbers copied and the frames shown lately saved
// to a file. A host fills in a Model and carries out what the user does through Host, as for the launcher. Text is
// UTF-8.

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace debug_view
{
struct Row
{
    std::string name;
    std::string value;
};

// A graph in place of a value, two lines high: bars side by side, the newest at the right, with nothing behind them.
struct Graph
{
    struct Bar
    {
        float value = 0;
        float line = 0; // where the line over the bars is, when the graph has one
        int tone = 0;   // 0 as any value, 1 worth a look, 2 bad
    };
    std::vector<Bar> bars; // oldest first. The newest are drawn when there are more than there is room for.
    float width = 2;       // of a bar at 100%
    size_t room = 60;      // the bars it is wide enough for
    float least = 1;       // the value at its top is at least this
    bool lined = false;
};

// A line: a name and its value.
struct Metric
{
    std::string id; // as Model::lines names it, so without a comma and not starting with a minus
    std::string name;
    std::string value;
    bool caution = false; // the value is worth a look, such as many frames skipped
    bool shown = true;    // until the user hides it, or shows it
    // Lines it shows in place of its own, such as each effect's time. They are hidden and moved as one, and without
    // any it shows its own line.
    std::vector<Row> rows;
    // Or a graph beside its name, in place of its value.
    std::optional<Graph> graph;
};

// The sizes the view goes between, in percent.
inline constexpr int kSmallestSize = 70;
inline constexpr int kLargestSize = 250;

struct Model
{
    std::vector<Metric> metrics; // every one there is, in the order they start in
    // The order the user gave them and the ones hidden: their ids with commas between, a minus before a hidden one,
    // such as "captured,-gpu,shown". Metrics it does not name come after the others.
    std::string lines;
    // Where the view was left: its top left corner, across and down the game from 0 to 1. It is moved over as far as
    // keeps all of it on the game, so at 1 it stays at the game's right side or its bottom, whatever its size.
    float x = 1;
    float y = 0;
    int size = 100; // in percent
    // The menu is open, so the view takes the mouse: it shows where to move it by and the corner that sizes it, each
    // line has a dot that hides it and can be dragged to another place, the hidden lines are listed under the others,
    // to be shown again, and Copy and Save CSV are under those.
    bool editing = false;
    // What the copied text starts with, such as Unishade's version.
    std::string about;
};

class Host
{
public:
    // Where the view was moved to and the size its corner left it at, as Model says them.
    virtual void Place(float x, float y) = 0;
    virtual void SetSize(int percent) = 0;
    // As Model::lines, after a line was hidden, shown or moved.
    virtual void SetLines(const std::string& lines) = 0;
    // Puts Text on the clipboard.
    virtual void Copy(const std::string& text) = 0;
    // Saves the frames shown while the view showed as a CSV file, and tells the user where it went.
    virtual void SaveFrames() = 0;

protected:
    ~Host() = default;
};

// Draws the view into the current Dear ImGui frame. scale is the window's scaling. Unless Model::editing, it is drawn
// over everything else and takes no input.
void Draw(const Model& model, Host& host, float scale);
// What Copy copies: Model::about, then every metric but the graphs on a line each, as "Name: value", in the order
// Model::lines keeps, the hidden ones too, since what is pasted into a report is better whole.
std::string Text(const Model& model);
} // namespace debug_view
