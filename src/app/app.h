#pragma once

#include "addons/addons.h"
#include "app/config.h"
#include "app/frame_limit.h"
#include "app/frame_stats.h"
#include "effects/effects.h"
#include "games/games.h"
#include "gpu/gpu.h"
#include "platform/platform.h"
#include "setup/setup.h"

#include <future>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

struct GLFWwindow;
struct ImGuiContext;

// The presets folder holds presets for all games, and one level of folders in it. A folder named after a saved
// game holds that game's presets.
struct PresetFolder
{
    fs::path path;
    std::string name;
    bool all = false;
    bool game = false;
    bool playing = false;
    std::vector<fs::path> presets;
};

// The presets in a folder, sorted by name.
std::vector<fs::path> PresetsIn(const fs::path& folder);

// Why a preset or folder name can't be used, or empty when it can. Presets move between Windows, macOS and Linux, so
// names follow Windows' rules too, and a leading dot would hide the file.
std::string PresetNameProblem(const std::string& name);

// A window with its own swapchain and Dear ImGui context: the launcher, or the overlay over the game.
struct UiWindow
{
    GLFWwindow* window = nullptr;
    Surface surface;
    ImGuiContext* context = nullptr;
    float scale = 1.0f;
    bool rescale = false; // the window's content scale changed
};

// What a screenshot saves: the game with effects, the game without them, both beside each other in one file, or
// both in a file each.
enum class ScreenshotKind
{
    Effects,
    Original,
    SideBySide,
    TwoFiles,
};

// The host: the launcher outside the game, and the overlay that redraws the game with effects and shows the
// menu. The same on every system.
class App
{
public:
    bool Init(std::string& error);
    void Run();
    void Shutdown();

    // Shows the launcher again after it was closed into the notification area or minimized, in front.
    void ShowLauncher();
    // Reads the frame rate limit of the game being played again, such as after Performance changed it.
    void UpdateFrameRateLimit();
    // Reads the marked interface of the game being played again, such as after the menu changed it.
    void UpdateUiMask();
    // Quits once the launcher asked about unsaved changes, if there are any. Signals quit without asking.
    void Quit();

    // For the launcher and the menu.
    void OpenMenu();
    // Gives input back to the game, unless the user went to another window.
    void CloseMenu(bool returnToGame = true);
    void ToggleOverlay();
    // An empty window goes back to finding saved games automatically.
    void Select(std::optional<platform::Window> window);
    void SaveGames();
    // As the menu lists them: the game being played, all games, then every other folder with presets.
    std::vector<PresetFolder> PresetFolders() const;
    // Other games' folders start closed, unless the active preset is in one. Folders opened or closed by hand
    // stay that way.
    bool FolderOpen(const PresetFolder& folder) const;
    // Where new presets go: the folder of the game being played, or the presets folder without one.
    fs::path NewPresetFolder() const;
    // Switches presets, saving or dropping unsaved changes as told. Returns false when there are unsaved changes
    // and neither was asked for.
    bool SwitchPreset(const fs::path& path, bool save, bool discard);
    bool NewPreset(const std::string& name, bool copyCurrent, std::string& error);
    // Moves a preset into a folder, creating it.
    bool MovePreset(const fs::path& preset, const fs::path& folder, std::string& error);
    void StepPreset(int step);
    // With copy the picture goes to the clipboard and no file is written.
    void RequestScreenshot(ScreenshotKind kind, bool copy = false);
    // Registers the new shortcuts and saves them. Keeps the old ones and returns false when one is taken.
    bool ChangeHotkeys(const InputHotkeys& hotkeys, std::string& error);
    // While the menu records a shortcut, every shortcut is let go so its keys reach the menu.
    void SuspendHotkeys(bool suspended);
    bool EffectsInstalled();
    // Reads the effect resolution of the game being played again, such as after Performance changed it. Effects run on
    // a picture this much of the game's size, upscaled to it.
    void UpdateEffectResolution();
    int effectResolution = 100;
#ifdef _WIN32
    // Reads HDR output of the game being played again, such as after Performance changed it.
    void UpdateHdrOutput();
    bool hdrOutput = false;
#endif
    // The frame rates and frame times the debug view shows.
    FrameStats frameStats;
    // The frames shown while it shows. SaveFrames writes them to a CSV file in the data folder, named after the time,
    // and says where it went.
    FrameHistory frameHistory;
    void SaveFrames();
    // What else it says about how the overlay runs.
    struct OverlayFacts
    {
        int frameRateLimit = 0; // the most frames a second it shows, or 0 for every frame
        int refreshRate = 0;    // of the monitor it is on
        bool onGpu = false;     // the game's picture comes on the graphics card rather than through memory
        bool hdr = false;       // and is kept HDR
        bool upscaled = false;  // the last frame was upscaled with FSR rather than stretched
    };
    OverlayFacts DescribeOverlay() const;
    // A short message at the bottom of the game, with an optional key before it.
    void ShowToast(std::string text, double seconds = 3.0, std::string key = {});
    std::string HotkeyText(int id) const;
    const std::vector<platform::Window>& Windows();

    Settings settings;
    fx::Runtime runtime;
    Addons addons;
    EffectSetup setup;
    std::vector<AutoGame> autoGames;
    // The games found installed, which the launcher offers the first time Unishade starts, until it has an answer.
    std::vector<FoundGame> foundGames;
    std::optional<platform::Window> selected;
    std::optional<platform::Window> active;
    // How the active window's process was started, read once for matching saved games.
    std::string activeExecutable;
    std::string activeCommand;
    // The saved game being played, by its folder's name. Empty for a window picked for this session only.
    std::string game;
    // Folders opened or closed by hand, by path.
    std::map<std::string, bool> folderOpen;
    // The launcher asks whether to save unsaved changes before quitting.
    bool quitAsked = false;
    // Started by Windows at sign-in: the launcher waits in the notification area, or minimized until there is one.
    bool startMinimized = false;
    bool captureEnabled = true;
    bool menuOpen = false;
    // The menu was closed and is still drawn on its way out, while the input is the game's again.
    bool menuClosing = false;
    bool launcherAnimating = false; // something in the launcher's last frame was still moving
    bool inFront = false; // the game or the overlay has focus
    bool effectsEnabled = true;
    bool comparing = false;     // effects off while the compare shortcut is held
    bool compareButton = false; // or the menu's compare button
    bool overlayVisible = false;
    bool showUiMask = false; // the interface mask tinted over the game, for this session
    // The effect variables whose controls the menu's last frame used and had under the cursor, for effects.
    const fx::Uniform* menuActiveUniform = nullptr;
    const fx::Uniform* menuHoveredUniform = nullptr;
    std::string toast;
    std::string toastKey;
    double toastUntil = 0;
    std::string lastCaptureError;
    UiWindow launcher;
    UiWindow overlay;

private:
    void EndSession();
    void OnHotkey(int id, bool pressed);
    void UpdateTarget();
    std::optional<platform::Window> GameInFront();
    void NoticeWindowless(const std::vector<GameProcess>& processes);
    void UpdateOverlay();
    void UpdateGameHotkeys();
    void UpdateInput();
    void RenderOverlay();
    void UpdateOverlayInterval();
    void RenderLauncher();
    void SaveScreenshot();
    void TakeScreenshots();
    void StartCapture(const platform::Window& window);
    void StopCapture();
    // Logs lastCaptureError unless it was the last one logged.
    void WarnCaptureError();
    // Whether another window of the game is above it, asked again a few times a second.
    bool GameCovered();
    void FollowGame();
    // Makes a preset the active one in Unishade.ini and for the game being played.
    void UsePreset(const fs::path& path);
    bool RegisterShortcut(const Shortcut& shortcut, const Hotkey& hotkey);
    bool HasFrame() const;
    fx::Runtime::Source Source() const;

    double effectsCheckTime = -10;
    bool effectsInstalled = false;

    platform::Frame frame;
    std::shared_ptr<void> inFlight; // the buffer of the frame the graphics card is drawing
    platform::Rect overlayBounds;
    bool gameHotkeys = false;
    bool hotkeysSuspended = false;
    bool menuFocused = false; // the overlay had focus since the menu opened
    bool startHintShown = false;
    bool screenshotRequested = false;
    ScreenshotKind screenshotKind = ScreenshotKind::Effects;
    bool screenshotCopy = false;
    // A screenshot being written: the message it shows once it is, and its file, or nothing for one that is copied.
    struct PendingScreenshot
    {
        std::future<std::string> message;
        std::string file;
    };
    std::vector<PendingScreenshot> screenshots;
    std::string screenshotStamp;                        // the second of the last screenshot
    int screenshotsInStamp = 0;
    // A picture size the effects could not make room for. The overlay stays hidden until the size changes.
    uint32_t failedWidth = 0;
    uint32_t failedHeight = 0;
    // For effects: the cursor in the previous frame, and the menu's state in its last frame.
    float lastMouseX = 0;
    float lastMouseY = 0;
    bool cursorKnown = false;
    float menuWheel = 0;
    bool menuActive = false;
    bool menuHovered = false;
    bool menuTyping = false; // a text field has the keyboard
    bool inputSkipped = false; // the keys could be read for the last frame, but nothing read them
    double nextSearch = 0;
    double nextScan = 0;                   // of every process
    platform::WindowId notGame = 0;        // the window in front, when it was not a saved game's
    std::map<int, double> windowlessSince; // saved games' processes without a window, since when
    std::set<int> windowlessNoticed;
    double lastOverlayFrame = 0;
    // The most frames a second the overlay shows, or 0, and the schedule renders keep to it. A new frame waits for its
    // turn in framePending.
    int frameRateLimit = 0;
    FrameLimit frameLimit;
    bool framePending = false;
    // Renders no new frame asked for, such as the menu's, are held to the refresh rate of the overlay's monitor. This
    // is the time between two of them, looked up again now and then since the overlay moves with the game.
    double overlayInterval = 1.0 / 60;
    double nextRefreshCheck = 0;
#ifdef _WIN32
    double nextHdrCheck = 0; // when the overlay's surface is asked again whether it can show HDR
#endif
    bool renderHeld = false; // a render was held back and is due once overlayInterval has passed
    bool upscaled = false;   // the last frame was upscaled with FSR
    double lastLauncherFrame = 0;
    double lastAutoSave = 0;
    double captureRetry = 0;
    // The window whose capture failed and is being tried again, and the last capture error logged. Both are cleared
    // once a frame arrives.
    platform::WindowId failingWindow = 0;
    std::string loggedCaptureError;
    bool gameCovered = false;
    double nextCoverCheck = 0;
    std::vector<platform::Window> windows;
    double windowsTime = -10;
};

extern App app;
