#pragma once

// The debug view, which Show debug info draws over the game: plain lines of text, each a name and its value, with
// nothing behind them, so they take little of the game's picture. A host fills in a Model, as it does for the launcher.
// Text is UTF-8.

#include <string>
#include <vector>

namespace debug_view
{
// A line: a name and its value.
struct Metric
{
    std::string name;
    std::string value;
    bool caution = false; // the value is worth a look, such as many frames skipped
};

struct Model
{
    std::vector<Metric> metrics; // from the top
};

// Draws the view into the current Dear ImGui frame, at the top right of the game, over everything else. It takes no
// input. scale is the window's scaling.
void Draw(const Model& model, float scale);
} // namespace debug_view
