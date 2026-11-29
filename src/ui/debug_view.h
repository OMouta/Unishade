#pragma once

// The debug view, which Show debug info draws over the game: plain lines of text, each a name and its value, with
// nothing behind them, so they take little of the game's picture. While the menu is open it can be moved and made
// bigger or smaller. A host fills in a Model and carries out what the user does through Host, as for the launcher. Text
// is UTF-8.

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

// The sizes the view goes between, in percent.
inline constexpr int kSmallestSize = 70;
inline constexpr int kLargestSize = 250;

struct Model
{
    std::vector<Metric> metrics; // from the top
    // Where the view was left: its top left corner, across and down the game from 0 to 1. It is moved over as far as
    // keeps all of it on the game, so at 1 it stays at the game's right side or its bottom, whatever its size.
    float x = 1;
    float y = 0;
    int size = 100; // in percent
    // The menu is open, so the view takes the mouse: it shows where to move it by and the corner that sizes it.
    bool editing = false;
};

class Host
{
public:
    // Where the view was moved to and the size its corner left it at, as Model says them.
    virtual void Place(float x, float y) = 0;
    virtual void SetSize(int percent) = 0;

protected:
    ~Host() = default;
};

// Draws the view into the current Dear ImGui frame. scale is the window's scaling. Unless Model::editing, it is drawn
// over everything else and takes no input.
void Draw(const Model& model, Host& host, float scale);
} // namespace debug_view
