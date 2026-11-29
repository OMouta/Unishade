#include "ui/debug_view.h"
#include "ui/kit.h"

#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace kit
{
ImTextureID Picture(const std::string&, float) { return ImTextureID_Invalid; }
ImU32 PictureTint(const std::string&) { return 0; }
ImTextureID GameImage(GameView, ImVec2*) { return ImTextureID_Invalid; }
} // namespace kit

// Dear ImGui's hooks for its test engine tell where each control of the last frame was, by its label.
namespace
{
struct Item
{
    ImGuiID id;
    ImRect rect;
    std::string label;
};
std::vector<Item> items;
} // namespace

void ImGuiTestEngineHook_ItemAdd(ImGuiContext*, ImGuiID id, const ImRect& bb, const ImGuiLastItemData*)
{
    items.push_back({ id, bb, {} });
}

void ImGuiTestEngineHook_ItemInfo(ImGuiContext*, ImGuiID id, const char* label, ImGuiItemStatusFlags)
{
    for (auto item = items.rbegin(); item != items.rend(); ++item)
        if (item->id == id)
        {
            item->label = label ? label : "";
            return;
        }
}

void ImGuiTestEngineHook_Log(ImGuiContext*, const char*, ...) {}

const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext*, ImGuiID)
{
    return nullptr;
}

namespace
{
bool Check(bool condition, const char* message)
{
    if (!condition)
        std::printf("Failed: %s\n", message);
    return condition;
}

class Host final : public launcher::Host
{
public:
    bool picking = false;
    bool add = true;
    std::optional<size_t> chosen;
    int closed = 0;
    std::vector<std::string> calls;

    void OpenPicker(bool adding) override { picking = true; add = adding; }
    void ChooseWindow(size_t window) override { chosen = window; picking = false; }
    void ClosePicker() override { ++closed; picking = false; }
    void AddInstalledGame(size_t) override {}
    void BrowseForGame() override {}
    void AddFoundGames(const std::vector<size_t>& games) override
    {
        std::string call = "found";
        for (const size_t game : games)
            call += " " + std::to_string(game);
        calls.push_back(call);
    }

    void UsePreset(size_t game, std::string_view preset) override { calls.push_back("use " + std::to_string(game) + " " + std::string(preset)); }
    void SaveChanges() override { calls.push_back("save"); }
    void DiscardChanges() override { calls.push_back("discard"); }
    void SetEffect(size_t effect, bool on) override { calls.push_back("effect " + std::to_string(effect) + (on ? " on" : " off")); }
    void RemoveEffect(size_t effect) override { calls.push_back("effect " + std::to_string(effect) + " removed"); }
    void MoveEffect(size_t from, size_t to) override { calls.push_back("move " + std::to_string(from) + " " + std::to_string(to)); }
    void CloseMenu() override { calls.push_back("close"); }
    void Quit(bool save) override { calls.push_back(save ? "quit saving" : "quit"); }
    void KeepRunning() override { calls.push_back("keep running"); }
    const launcher::EffectSettings* DescribeSettings(size_t) override { return &settings; }
    launcher::EffectSettings settings;

    void SetSwitch(launcher::Switch which, bool on) override
    {
        if (which == launcher::Switch::DebugInfo)
            calls.push_back(on ? "debug info on" : "debug info off");
    }
    void PressCard(size_t, size_t) override {}
    void OpenLink(size_t) override {}
    void OpenUrl(std::string_view) override {}
    void DismissNotices() override {}
    void DetectAutomatically() override {}
    void SetGameEnabled(size_t, bool) override {}
    bool RenameGame(size_t, std::string_view) override { return true; }
    void RemoveGame(size_t) override {}
    void UndoRemove() override {}
    void OpenPresetsFolder(size_t) override {}
    void SetPerformance(std::optional<size_t>, launcher::PerformanceSetting, int) override {}
    void SetUiMask(size_t, const std::vector<std::array<float, 5>>&) override {}
    void StepMenuSize(int) override {}
    void SetMenuSize(int) override {}
    void PlaceMenu(float, float) override {}
    void SetMenuButtons(launcher::MenuButtons) override {}
    void SetMenuOpacity(float) override {}
    void RecordShortcut(int) override {}
    void ClearShortcut(size_t) override {}
    void ResetShortcuts() override {}
    bool NewPreset(size_t, std::string_view) override { return true; }
    bool CopyPreset(size_t, std::string_view, std::string_view) override { return true; }
    bool RenamePreset(std::string_view, std::string_view) override { return true; }
    void MovePreset(std::string_view, std::string_view) override {}
    void DeletePreset(std::string_view) override {}
    void SetSetting(size_t, size_t, const launcher::EffectSetting&) override {}
    void ResetSettings(size_t, std::optional<size_t>) override {}
    void SetDefinition(size_t, size_t, std::string_view) override {}
    void PointAtSettings(size_t, std::optional<size_t>, std::optional<size_t>) override {}
    void Compare(bool) override {}
    void TakeScreenshot(bool) override {}
    void OpenScreenshots() override {}
    void DownloadEffects() override { calls.push_back("download"); }
    void ReloadEffects() override {}
    void OpenAddonsFolder() override {}
    void ShowingAddons() override { ++addonsShown; }
    int addonsShown = 0;

    void InstallAddon(size_t addon) override { calls.push_back("install " + std::to_string(addon)); }
    void CancelInstall(size_t addon) override { calls.push_back("cancel " + std::to_string(addon)); }
    void LoadAddon(size_t addon, bool load) override { calls.push_back((load ? "load " : "leave ") + std::to_string(addon)); }
    void SetAddon(size_t addon, bool on) override { calls.push_back("addon " + std::to_string(addon) + (on ? " on" : " off")); }
    void BypassAddon(size_t addon, bool bypassed) override { calls.push_back("addon " + std::to_string(addon) + (bypassed ? " bypassed" : " shown")); }
    const std::vector<launcher::EffectSetting>* DescribeAddonControls(size_t addon) override
    {
        calls.push_back("controls " + std::to_string(addon));
        return &controls;
    }
    void UseAddonControl(size_t addon, size_t control, const launcher::EffectSetting& value) override
    {
        calls.push_back("addon " + std::to_string(addon) + " control " + std::to_string(control) + " " + std::to_string(value.ints[0]));
    }
    // What DescribeAddonControls gives.
    std::vector<launcher::EffectSetting> controls;
    void SetAddonSetting(size_t addon, size_t setting, const launcher::EffectSetting& value) override
    {
        calls.push_back("addon " + std::to_string(addon) + " setting " + std::to_string(setting) + " " + std::to_string(value.ints[0]));
    }
};

void Frame(Host& host, const launcher::Model& model, launcher::Place place = launcher::Place::Window)
{
    items.clear();
    ImGui::NewFrame();
    launcher::Draw(model, host, 1, place);
    ImGui::Render();
}

void Frame(Host& host)
{
    launcher::Model model;
    if (host.picking)
        model.picker = launcher::Picker{ host.add, { { "Game window", "game.exe", "" } } };
    Frame(host, model);
}

// How many controls of the last frame have a label.
size_t Count(const char* label)
{
    return static_cast<size_t>(std::count_if(items.begin(), items.end(), [&](const Item& item) { return item.label == label; }));
}

// A control of the last frame that shares its ID with another, which Dear ImGui cannot tell apart.
std::optional<std::string> SharedId()
{
    for (size_t i = 0; i < items.size(); ++i)
        for (size_t j = i + 1; j < items.size(); ++j)
            if (items[i].id && items[i].id == items[j].id && items[i].rect.Min.x != items[j].rect.Min.x)
                return items[i].label.empty() ? "an unlabelled control" : items[i].label;
    return std::nullopt;
}

// The place of the nth control with a label in the last frame.
std::optional<ImVec2> Find(const char* label, size_t nth = 0)
{
    for (const Item& item : items)
        if (item.label == label && nth-- == 0)
            return item.rect.GetCenter();
    return std::nullopt;
}

// Presses and lets go of the left button on the nth control with a label. Returns false when there is none.
bool Click(Host& host, const launcher::Model& model, const char* label, size_t nth = 0, launcher::Place place = launcher::Place::Window)
{
    const std::optional<ImVec2> at = Find(label, nth);
    if (!at)
        return false;
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(at->x, at->y);
    Frame(host, model, place);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    Frame(host, model, place);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    Frame(host, model, place);
    Frame(host, model, place);
    return true;
}

// A second of frames, long enough for what opens or closes to get there.
void Settle(Host& host, const launcher::Model& model, launcher::Place place = launcher::Place::Window)
{
    for (int i = 0; i < 60; ++i)
        Frame(host, model, place);
}

void PressEscape(Host& host, const launcher::Model& model, launcher::Place place = launcher::Place::Window)
{
    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiKey_Escape, true);
    Frame(host, model, place);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    Frame(host, model, place);
}

void OpenPicker(Host& host, bool add)
{
    host.OpenPicker(add);
    host.chosen.reset();
    for (int i = 0; i < 3; ++i)
        Frame(host);
}

bool PickerTests(Host& host)
{
    ImGuiIO& io = ImGui::GetIO();
    bool ok = true;
    Frame(host);
    for (bool add : { true, false })
    {
        OpenPicker(host, add);
        const auto row = Find("window");
        ok &= Check(row.has_value(), "picker lists an open window");
        if (!row)
            break;
        io.AddMousePosEvent(row->x, row->y);
        Frame(host);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        Frame(host);
        ok &= Check(host.picking && host.closed == 0 && !host.chosen, "pressing a window row keeps the picker open");
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        Frame(host);
        ok &= Check(!host.picking && host.chosen == 0, "releasing a window row selects it");
        Frame(host);
    }

    OpenPicker(host, true);
    io.AddMousePosEvent(10, 10);
    Frame(host);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    Frame(host);
    ok &= Check(!host.picking && host.closed == 1 && !host.chosen, "clicking outside dismisses the picker");
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    Frame(host);
    return ok;
}

// Without effects nothing shows in a game, so the status offers the download where a new user looks first.
bool StatusTests(Host& host)
{
    bool ok = true;
    launcher::Model model;
    model.status.title = "Waiting for a game";
    Frame(host, model);
    ok &= Check(!Find("Download effects and presets"), "the status offers no download while effects are installed");
    model.status.canDownload = true;
    Frame(host, model);
    ok &= Check(Click(host, model, "Download effects and presets"), "the status offers the download when no effects are installed");
    ok &= Check(host.calls == std::vector<std::string>{ "download" }, "its button starts the download");
    return ok;
}

// A game being played with two presets of its own, the first in use.
launcher::Model PlayedGame(bool changed)
{
    launcher::Model model;
    model.editPresets = true;
    launcher::Game game{ .id = "game", .name = "Game", .executable = "game.exe", .running = true };
    game.presets = { { "a.ini", "A", "", true }, { "b.ini", "B", "" } };
    game.preset = "a.ini";
    game.changed = changed;
    model.games.push_back(std::move(game));
    return model;
}

// Switching presets with unsaved changes asks first, and switches only once they are saved or discarded.
bool UnsavedTests(Host& host)
{
    bool ok = true;
    launcher::Model model = PlayedGame(false);
    Settle(host, model);
    ok &= Check(Click(host, model, "next"), "the page of the game being played has the tray");
    ok &= Check(host.calls == std::vector<std::string>{ "use 0 b.ini" }, "a preset without unsaved changes switches at once");

    host.calls.clear();
    model = PlayedGame(true);
    Settle(host, model);
    Click(host, model, "next");
    Settle(host, model);
    ok &= Check(host.calls.empty(), "unsaved changes hold the switch");
    ok &= Check(Click(host, model, "Save"), "the switch asks what to do with the changes");
    ok &= Check(host.calls == std::vector<std::string>{ "save", "use 0 b.ini" }, "saving the changes then switches");

    host.calls.clear();
    Settle(host, model);
    Click(host, model, "next");
    Settle(host, model);
    // The question is above the tray's buttons, which offer Discard too.
    ok &= Check(Click(host, model, "Discard"), "the question offers to discard the changes");
    ok &= Check(host.calls == std::vector<std::string>{ "discard", "use 0 b.ini" }, "discarding the changes then switches");

    host.calls.clear();
    Settle(host, model);
    Click(host, model, "next");
    Settle(host, model);
    ok &= Check(Click(host, model, "Cancel"), "the question can be cancelled");
    ok &= Check(host.calls.empty(), "cancelling keeps the preset");
    return ok;
}
// The game being played with three effects, the first and the last on.
launcher::Model EffectsModel()
{
    launcher::Model model = PlayedGame(false);
    model.effects = launcher::Effects{ .list = { { "A@a.fx", "A", "a.fx", true }, { "B@b.fx", "B", "b.fx", false }, { "C@c.fx", "C", "c.fx", true } } };
    return model;
}

// The page of the game being played has the tray: a tile for each effect that is on.
bool EffectsTests(Host& host)
{
    bool ok = true;
    launcher::Model model = EffectsModel();
    Settle(host, model);
    ok &= Check(Count("effect") == 2, "the effects that are on have tiles, and the others wait in Add effect");
    ok &= Check(!Find("Got it"), "the tray says nothing about its tiles once the user has it");
    model.settings.menuHints = true;
    Settle(host, model);
    ok &= Check(Find("Got it").has_value(), "the tray says how its tiles work until then");
    model.settings.menuHints = false;
    Settle(host, model);
    ok &= Check(Click(host, model, "on"), "each tile has a dot");
    ok &= Check(host.calls == std::vector<std::string>{ "effect 0 off" }, "the dot turns the effect off");
    model.effects->list[0].on = false;
    model.effects->list[0].kept = true;
    Frame(host, model);
    ok &= Check(Count("effect") == 2, "an effect turned off keeps its tile, to be turned back on where it was");

    // Its settings can take it out of the preset.
    host.calls.clear();
    ok &= Check(Click(host, model, "effect"), "a tile opens its effect's settings");
    Settle(host, model);
    ok &= Check(Click(host, model, "Remove"), "the settings offer to remove the effect");
    ok &= Check(host.calls == std::vector<std::string>{ "effect 0 removed" }, "removing is not turning off");
    host.calls.clear();
    Settle(host, model);
    ok &= Check(Click(host, model, "Undo"), "removing offers to take it back");
    ok &= Check(host.calls == std::vector<std::string>{ "effect 0 on" }, "Undo turns the effect back on");
    model.effects->list[0].kept = false;
    Settle(host, model);
    ok &= Check(Count("effect") == 1, "an effect that was removed has no tile");

    // Dragging the first tile onto the other one runs its effect after that one.
    host.calls.clear();
    model = EffectsModel();
    Settle(host, model);
    const std::optional<ImVec2> first = Find("effect", 0), second = Find("effect", 1);
    ok &= Check(first && second, "both effects that are on have tiles");
    if (first && second)
    {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(first->x, first->y);
        Frame(host, model);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        Frame(host, model);
        for (int step = 1; step <= 8; ++step)
        {
            io.AddMousePosEvent(first->x + (second->x - first->x) * step / 8, first->y + (second->y - first->y) * step / 8);
            Frame(host, model);
        }
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        Frame(host, model);
        Frame(host, model);
    }
    ok &= Check(host.calls == std::vector<std::string>{ "move 0 2" }, "dropping a tile on another moves its effect there");
    return ok;
}
// Over the game the menu is a tray of the effects of the game being played, and Escape goes back to the game.
bool PanelTests(Host& host)
{
    bool ok = true;
    launcher::Model model = EffectsModel();
    model.games.insert(model.games.begin(), launcher::Game{ .id = "other", .name = "Other", .executable = "other.exe" });
    const auto panel = [&] { Frame(host, model, launcher::Place::Game); };
    // The tray rises into place when it opens.
    const auto settle = [&] { Settle(host, model, launcher::Place::Game); };
    settle();
    ok &= Check(Count("effect") == 2, "the tray has a tile for each effect that is on");
    ok &= Check(Find("power") && Find("back"), "the tray has the menu's buttons");
    if (const std::optional<ImVec2> dot = Find("on"))
    {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(dot->x, dot->y);
        panel();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        panel();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        panel();
    }
    ok &= Check(host.calls == std::vector<std::string>{ "effect 0 off" }, "a tile's dot turns its effect off");
    model.effects->list[0].on = false;
    model.effects->list[0].kept = true;
    panel();
    ok &= Check(Count("effect") == 2, "an effect turned off keeps its tile");
    launcher::Reset(launcher::Place::Game);
    settle();
    ok &= Check(Count("effect") == 2, "it still has its tile when the menu opens again");
    model.effects->list[0].on = true;
    model.effects->list[0].kept = false;
    settle();

    host.calls.clear();
    PressEscape(host, model, launcher::Place::Game);
    ok &= Check(host.calls == std::vector<std::string>{ "close" }, "Escape goes back to the game");

    // More opens the rest of the launcher over the game, which takes Escape first.
    launcher::Reset(launcher::Place::Game);
    settle();
    host.calls.clear();
    ok &= Check(Click(host, model, "more", 0, launcher::Place::Game), "the tray has More");
    settle();
    ok &= Check(Click(host, model, "Games", 0, launcher::Place::Game), "More opens the games");
    settle();
    ok &= Check(Count("game") == 2, "the games show over the game, as on the window's shelf");
    PressEscape(host, model, launcher::Place::Game);
    settle();
    ok &= Check(Count("game") == 0 && host.calls.empty(), "Escape closes them and leaves the menu open");
    return ok;
}
// The tray's buttons are on the side Settings keeps them on wherever the menu was left, and the tray stays on the game.
bool ButtonsTests(Host& host)
{
    bool ok = true;
    launcher::Model model = EffectsModel();
    const float height = ImGui::GetIO().DisplaySize.y;
    std::optional<ImVec2> power, tile;
    // Opens the menu where it was left this far down the game.
    const auto open = [&](launcher::MenuButtons buttons, float y) {
        model.settings.menuButtons = buttons;
        model.settings.menuX = 0.5f;
        model.settings.menuY = y;
        launcher::Reset(launcher::Place::Game);
        Settle(host, model, launcher::Place::Game);
        power = Find("power");
        tile = Find("effect");
        return power && tile;
    };
    ok &= Check(open(launcher::MenuButtons::Auto, 0.2f) && power->y < tile->y, "in the top half of the game the buttons are over the tiles");
    ok &= Check(open(launcher::MenuButtons::Auto, 0.8f) && power->y > tile->y, "and in the bottom half under them");
    ok &= Check(open(launcher::MenuButtons::Top, 0.5f) && power->y < tile->y, "buttons kept at the top are over the tiles in the bottom half too");
    ok &= Check(open(launcher::MenuButtons::Bottom, 0.4f) && power->y > tile->y, "and ones kept at the bottom under them in the top half");
    ok &= Check(power && std::abs(power->y - height * 0.4f) < 1, "they stay where the menu was left");
    ok &= Check(open(launcher::MenuButtons::Top, 0.98f) && power->y < tile->y && tile->y < height, "a tray without room under its buttons stays on the game");
    ok &= Check(open(launcher::MenuButtons::Bottom, 0.02f) && power->y > tile->y && tile->y > 0, "as does one without room over them");
    // A sheet has room to open there, and the tray moves over for it.
    ok &= Check(Click(host, model, "more", 0, launcher::Place::Game), "the tray has More there");
    Settle(host, model, launcher::Place::Game);
    const std::optional<ImVec2> games = Find("Games");
    power = Find("power");
    ok &= Check(games && power && games->y > 0 && games->y < power->y && power->y < height, "and a sheet opens on the game");
    launcher::Reset(launcher::Place::Game);
    return ok;
}
// Over the game the tray has a button that shows and hides the debug info, which the game's page has no use for.
bool DebugInfoTests(Host& host)
{
    bool ok = true;
    launcher::Model model = EffectsModel();
    model.settings.debugInfo = false;
    launcher::Reset(launcher::Place::Game);
    Settle(host, model, launcher::Place::Game);
    host.calls.clear();
    ok &= Check(Click(host, model, "debug info", 0, launcher::Place::Game), "the tray over the game has a debug info button");
    model.settings.debugInfo = true;
    Settle(host, model, launcher::Place::Game);
    ok &= Check(Click(host, model, "debug info", 0, launcher::Place::Game), "which stays while the debug info shows");
    ok &= Check(host.calls == std::vector<std::string>{ "debug info on", "debug info off" }, "it shows the debug info, then hides it");
    launcher::Reset(launcher::Place::Game);
    launcher::Reset(launcher::Place::Window);
    Settle(host, model);
    ok &= Check(Find("more") && !Find("debug info"), "the tray on the game's page has none");
    return ok;
}
// What the user does with the debug view, kept in the model the next frame draws.
class DebugHost final : public debug_view::Host
{
public:
    debug_view::Model model;
    std::vector<std::string> calls;

    void Place(float x, float y) override
    {
        model.x = x;
        model.y = y;
        calls.push_back("place");
    }
    void SetSize(int percent) override
    {
        model.size = percent;
        calls.push_back("size");
    }
    void SetLines(const std::string& lines) override
    {
        model.lines = lines;
        calls.push_back("lines " + lines);
    }
    void Copy(const std::string& text) override { copied = text; }
    std::string copied;
    void SaveFrames() override { calls.push_back("save"); }
};

void DebugFrame(DebugHost& host)
{
    items.clear();
    ImGui::NewFrame();
    debug_view::Draw(host.model, host, 1);
    ImGui::Render();
}

// Presses the left button on the nth control of the debug view with a label, moves the mouse that far and lets go.
// Returns false when there is no such control.
bool DebugDrag(DebugHost& host, const char* label, float x, float y, size_t nth = 0)
{
    const std::optional<ImVec2> from = Find(label, nth);
    if (!from)
        return false;
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(from->x, from->y);
    DebugFrame(host);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    DebugFrame(host);
    for (int step = 1; step <= 8; ++step)
    {
        io.AddMousePosEvent(from->x + x * static_cast<float>(step) / 8, from->y + y * static_cast<float>(step) / 8);
        DebugFrame(host);
    }
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    DebugFrame(host);
    DebugFrame(host);
    return true;
}

// The debug view is lines of text over the game, which the mouse goes through until the menu opens. Then it can be
// moved and sized, its lines hidden and put in another order, and it stays on the game.
bool DebugViewTests()
{
    bool ok = true;
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 display = io.DisplaySize;
    DebugHost host;
    // Three lines that show, and one that starts hidden.
    host.model.metrics = { { "shown", "Shown", "60 fps" },
                           { "skipped", "Skipped", "40% of frames", true },
                           { "gpu", "GPU", "A graphics card" },
                           { "limit", "Frame limit", "Off", false, false } };
    const float scale = kit::scale;
    ImGui::NewFrame();
    // Dear ImGui starts every frame with a window of its own.
    const size_t controls = items.size();
    const int windows = ImGui::GetCurrentContext()->WindowsActiveCount;
    debug_view::Draw(host.model, host, 2);
    ok &= Check(ImGui::GetForegroundDrawList()->VtxBuffer.Size > 0, "the debug view draws its lines over everything else");
    ok &= Check(items.size() == controls && ImGui::GetCurrentContext()->WindowsActiveCount == windows, "and makes nothing that takes input");
    ok &= Check(kit::scale == scale, "it leaves the scale of what is drawn after it alone");
    ImGui::Render();

    const auto about = [](float value, float expected) { return std::abs(value - expected) <= 2; };
    const auto onGame = [&] {
        const std::optional<ImVec2> bar = Find("move"), corner = Find("size");
        return bar && corner && bar->x > 0 && bar->y > 0 && corner->x > 0 && corner->x < io.DisplaySize.x && corner->y < io.DisplaySize.y;
    };
    host.model.editing = true;
    DebugFrame(host);
    const std::optional<ImVec2> start = Find("move");
    ok &= Check(start && start->x > display.x / 2 && start->y < display.y / 4 && onGame(), "with the menu open it has a bar, at the top right of the game");
    ok &= Check(DebugDrag(host, "move", -400, 300) && host.calls == std::vector<std::string>{ "place" }, "dragging the bar moves it");
    const std::optional<ImVec2> moved = Find("move");
    ok &= Check(start && moved && about(moved->x, start->x - 400) && about(moved->y, start->y + 300), "to where it was let go");
    DebugDrag(host, "move", 3000, 3000);
    ok &= Check(host.model.x == 1 && host.model.y == 1 && onGame(), "let go past the game's corner, it is kept in that corner");
    io.DisplaySize = ImVec2(500, 400);
    DebugFrame(host);
    ok &= Check(onGame(), "and stays on the game when the game's window gets smaller");
    io.DisplaySize = display;
    const std::optional<ImVec2> kept = Find("size"), keptBar = Find("move");
    host.model.x = host.model.y = 0.2f;
    DebugFrame(host);
    const std::optional<ImVec2> loose = Find("size"), looseBar = Find("move");
    ok &= Check(kept && keptBar && loose && looseBar && kept->x < keptBar->x && loose->x > looseBar->x, "its corner is on the side it grows toward");

    host.calls.clear();
    ok &= Check(DebugDrag(host, "size", 60, 0) && host.model.size > 100 && host.calls == std::vector<std::string>{ "size" }, "dragging the corner makes it bigger");
    DebugDrag(host, "size", -3000, 0);
    ok &= Check(host.model.size == debug_view::kSmallestSize, "down to its smallest size");
    DebugDrag(host, "size", 3000, 0);
    ok &= Check(host.model.size == debug_view::kLargestSize && onGame(), "and up to its largest");

    // The lines that show come first, then the hidden one.
    host.model.size = 100;
    host.calls.clear();
    DebugFrame(host);
    ok &= Check(Count("line") == 3 && Count("on") == 4, "a line that shows can be dragged, and every line has a dot");
    ok &= Check(DebugDrag(host, "on", 0, 0) && host.calls == std::vector<std::string>{ "lines -shown,skipped,gpu,-limit" }, "the dot of a line that shows hides it");
    ok &= Check(Count("line") == 2 && Count("on") == 4, "a hidden line is listed under the ones that show");
    ok &= Check(DebugDrag(host, "on", 0, 0, 3) && host.model.lines == "-shown,skipped,gpu,limit", "where its dot shows it again");
    ok &= Check(DebugDrag(host, "line", 0, 40) && host.model.lines == "-shown,gpu,limit,skipped", "dragging a line down puts it under the lines it passed");
    ok &= Check(DebugDrag(host, "line", 0, -20, 2) && host.model.lines == "-shown,gpu,skipped,limit", "and dragging one up puts it over the line above it");
    host.calls.clear();
    DebugDrag(host, "line", 0, 2);
    ok &= Check(host.calls.empty(), "a press that does not move leaves the lines as they are");
    host.model.lines = "gpu,gone,-skipped";
    DebugFrame(host);
    DebugDrag(host, "on", 0, 0);
    ok &= Check(host.model.lines == "-gpu,-skipped,shown,-limit", "a line the kept order does not name comes after the others, shown or hidden as it starts");

    // Rows of its own, as each effect's time is one, and a graph, which is two lines high.
    DebugHost rows;
    rows.model.editing = true;
    rows.model.metrics = { { "first", "First", "1" },
                           { "times", "Effect times", "-", false, true, { { "Curves", "0.40 ms" }, { "Bloom", "1.20 ms" } } },
                           { "last", "Last", "2" },
                           { "rates", "Frame rates", "", false, true, {}, debug_view::Graph{ { { 60, 60, 0 }, { 20, 60, 2 } }, 3, 60, 30, true } } };
    DebugFrame(rows);
    const std::optional<ImVec2> first = Find("line", 0), last = Find("line", 2), graph = Find("line", 3);
    ok &= Check(first && last && about(last->y - first->y, 54), "a metric with rows has a line for each row");
    ok &= Check(last && graph && about(graph->y - last->y, 27), "and a graph the room of two lines");
    ok &= Check(DebugDrag(rows, "line", 0, 30) && rows.model.lines == "times,first,last,rates", "rows change places with another line as one");

    rows.model.about = "Unishade 1.2.3";
    ok &= Check(DebugDrag(rows, "Copy", 0, 0) && rows.copied == "Unishade 1.2.3\nCurves: 0.40 ms\nBloom: 1.20 ms\nFirst: 1\nLast: 2\n",
                "Copy copies each number on a line of its own, in the lines' order, without the graph");
    DebugFrame(host);
    ok &= Check(DebugDrag(host, "Copy", 0, 0) && host.copied == "GPU: A graphics card\nSkipped: 40% of frames\nShown: 60 fps\nFrame limit: Off\n",
                "the hidden lines too");
    host.calls.clear();
    ok &= Check(DebugDrag(host, "Save CSV", 0, 0) && host.calls == std::vector<std::string>{ "save" }, "Save CSV asks for the file of frames");

    host.model.editing = false;
    DebugFrame(host);
    ok &= Check(!Find("move") && !Find("size") && !Find("on"), "the bar, the corner and the dots go when the menu closes");
    const auto drawn = [&] {
        ImGui::NewFrame();
        debug_view::Draw(host.model, host, 1);
        const int vertices = ImGui::GetForegroundDrawList()->VtxBuffer.Size;
        ImGui::Render();
        return vertices;
    };
    host.model.lines.clear();
    const int usual = drawn();
    host.model.lines = "-skipped";
    const int fewer = drawn();
    host.model.lines = "limit";
    const int more = drawn();
    host.model.lines = "-shown,-skipped,-gpu";
    ok &= Check(fewer > 0 && fewer < usual && usual < more && drawn() == 0, "and then only the lines that show are drawn");
    return ok;
}
// The first time Unishade starts, the window offers the games found installed.
bool FoundTests(Host& host)
{
    bool ok = true;
    launcher::Model model;
    Settle(host, model);
    ok &= Check(Count("found") == 0, "nothing is offered when no games were found");
    model.found = { { "First", "Steam" }, { "Second", "Epic Games" }, { "Third", "" } };
    Settle(host, model);
    ok &= Check(Count("found") == 3, "each game found is offered");
    Click(host, model, "Add");
    ok &= Check(host.calls.empty(), "Add waits for a game to be picked");
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(4, 4);
    Frame(host, model);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    Frame(host, model);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    Frame(host, model);
    ok &= Check(host.calls.empty() && Count("found") == 3, "a click beside the list does not answer it");
    ok &= Check(Click(host, model, "found", 1) && Click(host, model, "found", 2) && Click(host, model, "found", 2) && Click(host, model, "Add"),
                "games are picked and unpicked with a click");
    ok &= Check(host.calls == std::vector<std::string>{ "found 1" }, "Add adds the ones picked");
    host.calls.clear();
    ok &= Check(Click(host, model, "Skip"), "the list can be skipped");
    ok &= Check(host.calls == std::vector<std::string>{ "found" }, "which adds none");
    model.found.clear();
    Settle(host, model);
    ok &= Check(Count("found") == 0, "the list goes once it is answered");
    launcher::Reset(launcher::Place::Window);
    return ok;
}
// Settings stays where it is and as large as it is when its tab changes.
bool SettingsTests(Host& host)
{
    bool ok = true;
    launcher::Model model;
    model.settings.performance = launcher::Performance{};
    Settle(host, model);
    ok &= Check(Click(host, model, "settings"), "the window has a Settings button");
    Settle(host, model);
    const std::optional<ImVec2> done = Find("Done"), general = Find("General");
    ok &= Check(done && general && Click(host, model, "About"), "Settings has tabs");
    Settle(host, model);
    const std::optional<ImVec2> doneAfter = Find("Done"), generalAfter = Find("General");
    ok &= Check(done && doneAfter && general && generalAfter && done->x == doneAfter->x && done->y == doneAfter->y && general->y == generalAfter->y,
                "a shorter tab leaves the window's size and place alone");
    launcher::Reset(launcher::Place::Window);
    return ok;
}
// The dark theme draws the same controls, so nothing is laid out by a color.
bool DarkTests(Host& host)
{
    bool ok = true;
    launcher::Model model = EffectsModel();
    launcher::Reset(launcher::Place::Game);
    Settle(host, model, launcher::Place::Game);
    const size_t light = items.size();
    model.settings.darkMenu = true;
    Settle(host, model, launcher::Place::Game);
    ok &= Check(items.size() == light && kit::spectrum::Dark(), "the tray has the same controls in the dark theme");
    model.settings.darkMenu = false;
    Settle(host, model, launcher::Place::Game);
    ok &= Check(!kit::spectrum::Dark(), "and goes back to the light one");
    launcher::Reset(launcher::Place::Game);
    return ok;
}
// Quitting with unsaved changes waits for the answer to whether to save them.
bool QuitTests(Host& host)
{
    bool ok = true;
    launcher::Model model = PlayedGame(true);
    model.quitting = "A";
    Frame(host, model);
    Frame(host, model);
    ok &= Check(Click(host, model, "Save"), "quitting asks about unsaved changes");
    ok &= Check(host.calls == std::vector<std::string>{ "quit saving" }, "Save saves them and quits");
    host.calls.clear();
    Frame(host, model);
    Frame(host, model);
    ok &= Check(Click(host, model, "Cancel"), "the question can be cancelled");
    ok &= Check(host.calls == std::vector<std::string>{ "keep running" }, "Cancel keeps Unishade running");
    model.quitting.clear();
    // It fades away.
    Settle(host, model);
    ok &= Check(!Find("Don't save"), "the question goes once nothing asks it");
    return ok;
}
// An official add-on that is on with a setting, one that can be installed, and one that waits to be allowed.
std::vector<launcher::Addon> Addons()
{
    using launcher::AddonState;
    launcher::EffectSetting detail{ .control = launcher::EffectSetting::Control::Check, .floating = false, .label = "Detail", .resettable = false };
    return { { .id = "unishade.depth", .name = "Depth", .version = "1.0.0", .author = "Unishade", .folder = "unishade.depth", .official = true,
               .state = AddonState::On, .settings = { detail } },
             { .id = "unishade.dlss5", .name = "DLSS5", .version = "1.0.0", .author = "Unishade", .folder = "unishade.dlss5", .official = true,
               .state = AddonState::Available },
             { .id = "folder:mine", .name = "Mine", .version = "0.1", .author = "Someone", .folder = "mine", .state = AddonState::Pending } };
}

// Add-ons installs official add-ons, asks about files that are not official, and turns add-ons on and off.
bool AddonsTests(Host& host)
{
    bool ok = true;
    launcher::Model model;
    const int shown = host.addonsShown;
    Frame(host, model);
    ok &= Check(!Find("addons"), "without add-ons there is no Add-ons button");
    model.addons = Addons();
    Frame(host, model);
    ok &= Check(host.addonsShown == shown, "the host is not asked to look for official add-ons while the Add-ons page is closed");
    ok &= Check(Click(host, model, "addons"), "the window has an Add-ons button");
    Settle(host, model);
    ok &= Check(host.addonsShown > shown, "and is while the page shows");
    ok &= Check(Click(host, model, "Install"), "an official add-on that is not installed offers Install");
    ok &= Check(Click(host, model, "Load"), "an add-on that is not official asks whether to load it");
    ok &= Check(Click(host, model, "Don't load"), "it can be left unloaded");
    ok &= Check(Click(host, model, "switch"), "an add-on that is installed can be turned off");
    ok &= Check(host.calls == std::vector<std::string>{ "install 1", "load 2", "leave 2", "addon 0 off" }, "each control acts on its own add-on");

    host.calls.clear();
    (*model.addons)[1].state = launcher::AddonState::Installing;
    (*model.addons)[1].progress = 0.5f;
    Frame(host, model);
    ok &= Check(!Find("Install"), "an add-on that installs cannot be installed again");
    ok &= Check(Click(host, model, "Cancel"), "an install can be cancelled");
    (*model.addons)[1].state = launcher::AddonState::Available;
    (*model.addons)[1].error = "The download does not match its checksum.";
    Frame(host, model);
    ok &= Check(Click(host, model, "Try again"), "a failed install can be tried again");
    (*model.addons)[0].state = launcher::AddonState::Failed;
    (*model.addons)[0].error = "It did not start.";
    Frame(host, model);
    ok &= Check(Click(host, model, "switch"), "a failed add-on can be turned on");
    ok &= Check(host.calls == std::vector<std::string>{ "cancel 1", "install 1", "addon 0 on" }, "turning a failed add-on on tries it again");

    host.calls.clear();
    ok &= Check(!Find("Update"), "an add-on that is the one Unishade offers has no update");
    (*model.addons)[0].state = launcher::AddonState::On;
    (*model.addons)[0].error.clear();
    (*model.addons)[0].update = true;
    Frame(host, model);
    ok &= Check(Click(host, model, "Update"), "an official add-on of another version offers Update");
    ok &= Check(Click(host, model, "switch"), "and still has its switch");
    ok &= Check(host.calls == std::vector<std::string>{ "install 0", "addon 0 off" }, "updating installs it again");
    return ok;
}

// The settings of the add-ons that are on are in the More of the tray of the game being played, since its preset keeps
// them.
bool AddonSettingsTests(Host& host)
{
    bool ok = true;
    // Tall enough for the whole page.
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 size = io.DisplaySize;
    io.DisplaySize.y = 1400;
    // The test before leaves the Add-ons window open, and a click beside it would only close it.
    launcher::Reset(launcher::Place::Window);
    launcher::Model model = EffectsModel();
    model.addons = Addons();
    Settle(host, model);
    ok &= Check(Click(host, model, "more"), "the tray on the game's page has More");
    Settle(host, model);
    ok &= Check(Click(host, model, "Add-ons"), "More has the add-ons that are on");
    Settle(host, model);
    host.calls.clear();
    // Above the page's own choices, which follow the tray.
    ok &= Check(Click(host, model, "switch"), "the setting can be changed");
    ok &= Check(host.calls == std::vector<std::string>{ "addon 0 setting 0 1" }, "the change goes to the add-on");
    // Controls the add-on draws itself come under its settings, asked for while they show.
    using Control = launcher::EffectSetting::Control;
    (*model.addons)[0].controls = true;
    host.controls = { { .control = Control::Heading, .label = "Status" },
                      { .control = Control::Text, .label = "The model is loading." },
                      { .control = Control::Progress, .label = "Loading", .floats = { 0.5f } },
                      { .control = Control::Button, .label = "Start again" } };
    host.calls.clear();
    Settle(host, model);
    ok &= Check(std::find(host.calls.begin(), host.calls.end(), "controls 0") != host.calls.end(), "the add-on's own controls are asked for while they show");
    host.calls.clear();
    ok &= Check(Click(host, model, "Start again"), "they show under its settings");
    ok &= Check(std::find(host.calls.begin(), host.calls.end(), "addon 0 control 3 0") != host.calls.end(), "using one goes to the add-on by its place");
    (*model.addons)[0].controls = false;
    host.controls.clear();
    (*model.addons)[0].state = launcher::AddonState::Off;
    Settle(host, model);
    ok &= Check(!Find("Add-ons"), "an add-on that is off shows no settings");
    model.games[0].running = false;
    (*model.addons)[0].state = launcher::AddonState::On;
    Settle(host, model);
    ok &= Check(!Find("more"), "settings show only while the game is played");
    io.DisplaySize = size;
    return ok;
}

// The window and the menu, with an effect's settings open and each of the launcher's windows, have controls Dear
// ImGui can tell apart.
bool IdTests(Host& host)
{
    bool ok = true;
    launcher::Model model = EffectsModel();
    model.settings.performance = launcher::Performance{};
    model.settings.shortcuts = { { "Open the menu", "", "Home", true }, { "Screenshot", "", "F9" } };
    model.games[0].performance = launcher::Performance{};
    model.games.push_back(launcher::Game{ .id = "other", .name = "Other", .executable = "other.exe" });
    model.addons = Addons();
    model.discord = launcher::Discord{ .on = true, .status = "Showing Game on Discord." };
    model.cards = { { .title = "Unishade 9.9.9 is available", .text = "Download the new Setup and run it.", .attention = true, .buttons = { "Download" } } };
    model.notices = { { launcher::Level::Warning, "See https://unishade.me/docs/ for help." } };
    model.links = { "Open log", "Docs" };
    using Control = launcher::EffectSetting::Control;
    host.settings = { .tooltip = "Does things.",
                      .settings = { { .control = Control::Slider, .label = "Amount", .category = "Look", .range = true, .max = 1 },
                                    { .control = Control::Check, .floating = false, .label = "On", .category = "Look" },
                                    { .control = Control::Drag, .count = 2, .label = "Focus" } },
                      .definitions = { { "QUALITY", "", "1" } } };
    for (const launcher::Place place : { launcher::Place::Window, launcher::Place::Game })
    {
        launcher::Reset(place);
        Settle(host, model, place);
        const auto check = [&](const char* page) {
            if (const std::optional<std::string> shared = SharedId())
            {
                std::printf("Failed: %s shares its ID on %s %s\n", shared->c_str(), page, place == launcher::Place::Game ? "over the game" : "in the window");
                ok = false;
            }
        };
        const auto press = [&](const char* label) {
            Click(host, model, label, 0, place);
            Settle(host, model, place);
        };
        const auto escape = [&] {
            PressEscape(host, model, place);
            Settle(host, model, place);
        };
        press("effect");
        check("the game's page");
        if (place == launcher::Place::Window)
        {
            press("settings");
            check("Settings");
            for (const char* page : { "Performance", "Shortcuts", "Discord", "About" })
            {
                press(page);
                check(page);
            }
            escape();
            press("addons");
            check("Add-ons");
            escape();
            press("messages");
            check("Messages");
            escape();
            Click(host, model, "game", 1, place);
            Settle(host, model, place);
            check("the page of a game that is not played");
        }
        else
        {
            press("more");
            press("Menu");
            check("More");
            // Add-ons last, since the tray's own tab of that name comes first.
            for (const char* window : { "Games", "Settings", "Messages", "Add-ons" })
            {
                press(window);
                check(window);
                escape();
            }
        }
    }
    return ok;
}
} // namespace

int main()
{
    ImGuiContext* context = ImGui::CreateContext();
    context->TestEngineHookItems = true;
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.DisplaySize = ImVec2(1000, 750);
    io.DeltaTime = 1.0f / 60;
    // The launcher measures capitals at 100 pixels. Bake that size without a renderer for dynamic fonts.
    ImFontConfig font;
    font.SizePixels = 100;
    io.Fonts->AddFontDefault(&font);
    unsigned char* pixels = nullptr;
    int width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

    bool ok = true;
    {
        Host host;
        ok &= PickerTests(host);
    }
    {
        Host host;
        ok &= StatusTests(host);
    }
    {
        Host host;
        ok &= UnsavedTests(host);
    }
    {
        Host host;
        ok &= EffectsTests(host);
    }
    {
        Host host;
        ok &= PanelTests(host);
    }
    {
        Host host;
        ok &= ButtonsTests(host);
    }
    {
        Host host;
        ok &= DebugInfoTests(host);
    }
    ok &= DebugViewTests();
    {
        Host host;
        ok &= DarkTests(host);
    }
    {
        Host host;
        ok &= FoundTests(host);
    }
    {
        Host host;
        ok &= SettingsTests(host);
    }
    {
        Host host;
        ok &= QuitTests(host);
    }
    {
        Host host;
        ok &= AddonsTests(host);
    }
    {
        Host host;
        ok &= AddonSettingsTests(host);
    }
    {
        Host host;
        ok &= IdTests(host);
    }

    kit::ForgetContext(context);
    ImGui::DestroyContext(context);
    return ok ? 0 : 1;
}
