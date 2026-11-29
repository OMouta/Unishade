# How Unishade works inside

The docs pages say what to click. These notes say what Unishade does underneath, taken from the source of 0.7.0, so you can explain why something behaves as it does and read a log.

## What it does to a frame

Unishade is a program of its own that runs beside the game. For every picture the game draws:

1. It copies the picture of the game's window with the system's capture API: Windows.Graphics.Capture on Windows, ScreenCaptureKit on macOS, XComposite on Linux.
2. It runs the preset's effects on that copy, on the graphics card, with its own effect runtime on Vulkan 1.1.
3. It shows the result in a borderless window of its own, the overlay, placed exactly over the game's window. Clicks pass through the overlay to the game until the menu opens.

The game keeps drawing underneath, unchanged. Unishade injects no code, reads none of the game's memory and puts no files in the game's folder. Whether a game's anti-cheat accepts being captured and covered is that game's decision. Asked about bans, say what Unishade does and that nobody can promise more.

Everything else follows from Unishade having only the finished picture:

- It has no depth buffer, motion vectors or normals from the game. See Depth.
- The game's own interface (HUD, chat, menus) is part of the picture, so effects change it too. See The game's interface.
- The game needs a window to copy, so windowed or borderless.
- The overlay shows each picture a little after the game drew it. Debug info's **Latency** is the milliseconds from copy to display, and **Skipped** is the share of the game's frames Unishade did not show.

## It runs ReShade's effects, without ReShade

Since 0.7.0 there is no ReShade DLL anywhere. Unishade has ReShade 6.8.0's effect compiler built in, compiles `.fx` files to SPIR-V and runs them itself. Effects see `__RESHADE__` as 60800 and Vulkan as the renderer.

- ReShade's menu, `ReShade.ini` and ReShade add-ons (`.addon32`, `.addon64`) are not used and cannot be loaded. Unishade's add-ons are its own kind.
- Presets are ReShade's `.ini` files and move both ways. Saving keeps comments and the entries of effects that are not installed.
- Effects can read the keyboard, mouse, timers and the other values ReShade sets. A preset's technique shortcuts work.
- A texture semantic other than `COLOR` and `DEPTH`, such as motion vectors, reads as zero.

Unishade 0.6.3 and earlier on Windows was built differently: real ReShade ran inside `Unishade.exe`, with `dxgi.dll` beside it, ReShade's own menu, add-ons picked in Setup and settings in `ReShade.ini` and `RobloxShadeHost.ini`. Someone describing any of those is on an old version, which the docs no longer cover. Setup upgrades it in place and keeps presets and settings. The log's first line is `Unishade <version> on <system>`.

## Depth

Without the Depth add-on turned on, every depth sample reads 0, so ambient occlusion, depth of field, fog and other depth effects do nothing useful. No setting in the effect fixes that.

With it, a neural network (Depth Anything V2 Small) guesses depth from the picture alone. It runs through DirectML on Windows and Core ML on a Mac.

- The depth is relative, not measured. The nearest thing in view sits near 0 and far things at the far plane. The whole sky gets one value.
- It runs beside the frames. A frame that arrives while the last guess is still being worked out reuses that guess, so depth can trail fast motion.
- **Detail** (Ultra, High, Medium, Low, starting at High) sets how large a picture the network sees. Lower is faster and loses fine detail.
- Depth arrives the way ReShade's defaults expect: not reversed, not upside down, not logarithmic, far plane 1000. `PreprocessorDefinitions` under `[GENERAL]` in `Unishade.ini` holds those `RESHADE_DEPTH_*` values, so ReShade guides about flipping or reversing depth do not apply.

## The game's interface

The menu's settings have two ways to keep effects off the game's interface, both under **Game**, both off to start and both kept per game:

- **Game interface > Mark** draws up to 16 rectangles over it by hand.
- **Detect the game's interface** finds it by watching for parts that stay still while the scene around them moves. It learns while the game is played and remembers what it found for that game.

Masked parts are filled in from the scene around them before effects run, and the game's own pixels go back on top after. **Show the interface mask** tints what is masked.

## When effects show

The overlay shows while effects are on and the game is in front or the menu is open. On Windows it also stays while another window is in front, sitting directly above the game so that window covers it. **Keep effects visible when another window is in front** in Settings turns that off. It hides while the game is minimized, and on a Mac while one of the game's dialogs is over it. While hidden, Unishade copies only a few pictures a second.

**Show effects** off stops copying the game altogether.

The overlay follows the game's window. Effects are compiled for one picture size, so after the window changes size they compile again, and the old ones show stretched for a moment.

## How a game is found

Unishade compares the program that owns a window with the entries in `games.ini`. It looks at the window in front twice a second, and at every running program every two seconds while it has no game. An entry is one of:

- a file name, such as `RobloxPlayerBeta.exe`, which matches that program in any folder;
- a full path, which matches only that file;
- a folder ending in a slash, which matches every program in it. Steam and Epic games found installed are saved this way.

Roblox on Windows puts every version in a new folder. Picked from the list of installed games, at the first start or under **+**, it is saved by file name and keeps working. Picked by its open window, it is saved by full path, and stops being found after Roblox updates. The fix is to remove it from the shelf, click **+** and pick Roblox from the installed list instead of from the open windows.

On macOS and Linux, Roblox is on the shelf from the start, as `RobloxPlayer` on a Mac and as `sober` and `RobloxPlayerBeta.exe` on Linux. Wine and Proton games are saved by their `.exe` name.

Windows hides the path of some programs from Unishade, such as one running as administrator. Entries saved with a path or folder do not match those, and picking such a window answers that it "has closed".

## Files

Everything is in the data folder: the folder of `Unishade.exe` on Windows (`%LOCALAPPDATA%\Programs\Unishade` unless Setup was told otherwise), `~/Library/Application Support/Unishade` on macOS, `~/.local/share/unishade` on Linux.

| Path | Holds |
| --- | --- |
| `Unishade.ini` | Settings. `[INPUT]` shortcuts, `[HOST]` the menu and launcher, `[GENERAL]` the preset and effect folders, `[PERFORMANCE]` and `[PERFORMANCE.<game>]` frame rate, effect resolution, HDR and the interface mask, `[GAMEPRESETS]` each game's last preset |
| `games.ini` | The shelf. A damaged one is kept as `games.ini.damaged` |
| `Unishade.log` | This run. `Unishade.old.log` is the run before |
| `presets` | Presets for all games, and a folder per game named after it |
| `reshade-shaders` | `Shaders` and `Textures`, searched with their subfolders |
| `Addons` | A folder per add-on |
| `cache` | Compiled effects |

A preset `.ini` dropped into `presets` or a game's folder is listed within a couple of seconds. An `.fx` file dropped into `reshade-shaders/Shaders` loads by itself, with its textures in `Textures`. Two effect files with the same name count as one, and the first found is used.

## Effects

**Download effects and presets** gets every package on ReShade's official list, effect and texture files only, plus the presets `GenericPreset1` and `GenericPreset2`. Downloading again replaces the packages' files, so edits to them are lost. Files the user added and presets that already exist stay.

The preset's effects compile first. The rest of the library compiles in the background at low priority, which can take minutes the first time, and the menu lists effects as they arrive. Compiled effects are cached, so later starts are quick.

- An effect that does not compile is left out. **Add effect** lists it under **Did not compile** with the compiler's errors, and the log has `<file> did not compile: <first error>`.
- "The preset uses `<file>`, which is not installed." means the file is missing or did not compile.
- A tile that says **Failed** compiled but could not start on the graphics card. The message is "`<file>` could not start: `<reason>`".
- An effect's settings list its preprocessor definitions. Enter applies a value and the effect compiles again.

## Performance and HDR

- **Frame rate** (Follow game, 120, 60, or a custom 30 to 500) caps how often Unishade redraws. It never changes the game's own frame rate.
- **Effect resolution** (100%, 75%, 50%) is on every system. Effects run on a smaller picture and FSR 1 upscales the result. Screenshots get smaller too.
- **HDR output** is Windows only and off to start. Off, an HDR game's picture is turned into SDR for effects, since most effects are made for SDR. On, it stays HDR where the display shows HDR.

Unishade draws with the graphics card the log names in `Graphics: <card> (Vulkan <version>)`. With two cards it takes a dedicated one before an integrated one, except on Linux, where the card that draws the display comes first when the system says which it is.

## Add-ons

A Unishade add-on is a library loaded into Unishade itself, working on the picture before or after effects. A crash in one is a crash of Unishade.

- Depth has builds for Windows and Apple silicon Macs, DLSS5 for Windows. Neither has one for Linux.
- Unishade downloads its own add-ons from the project's GitHub releases and checks every file's SHA-256. A released Unishade for Windows only installs a library signed by Unishade's publisher. A beta also takes beta add-ons, which are unsigned.
- DLSS5 runs NVIDIA's DLSS model on the copied picture before effects, with the same size in and out. It changes the look. It does not upscale the game or raise its frame rate. It works out motion from the picture and takes depth from the Depth add-on when that is on.
- DLSS5 needs Unishade to draw with the NVIDIA card. "DLSS5 runs on the NVIDIA graphics card, and Unishade draws with another one." means the `Graphics:` line names a different card.
- "`<add-on>` stopped: `<error>`" means it turned itself off. Its switch tries again.
- Whether a picture-changing add-on is on, and its settings, are saved in the preset. Depth's detail is saved in `Unishade.ini`.

## Starting, updating, quitting

Only one Unishade runs at a time. On Windows and macOS, starting it again brings the running one forward. On Windows, closing the window leaves it running in the notification area, and **Start with Windows** starts it there. With **Check for updates** on, Unishade asks GitHub for a newer version once each time it starts.

## Reading Unishade.log

Lines look like `2026-11-29 14:03:11.512 INFO [tid=1 +5321ms] text`.

| Line | Means |
| --- | --- |
| `Unishade <version> on <system>` | The version and system, at the top |
| `Graphics: <card> (Vulkan x.y.z)` | The card effects run on |
| `Frames stay on the graphics card: yes` | The fast path. `no, they are copied through memory` still works, slower |
| `Waiting for a supported game...` | No saved game's window was found yet |
| `Attaching: window=…, executable=…` then `Capturing <game>` | A game was found and its picture is being copied |
| `Could not capture <game>: <reason>` | The system refused the copy. Unishade tries again every two seconds |
| `Overlay placed: bounds=…` | The overlay is showing |
| `Overlay hidden: capture=, frame=, sized=, in_front=, menu=, keep_visible=, covered=` | Why it hid. `frame=0` no picture arrived, `in_front=0` the game is not in front, `covered=1` a window of the game is over it |
| `State: … capture=, visible=, in_front=, frame=WxH, effects_loading=, device_lost=, preset=` | A summary every 30 seconds. `visible=1` with a frame size means effects are showing |
| `Effects the preset uses loaded: N compiled (M from the cache), K failed.` | How the preset's effects compiled |
| `The graphics card stopped responding (Vulkan device lost)` | The driver reset. Only restarting Unishade recovers |

A Unishade that will not start says why in a window: "Vulkan is not installed" or "Vulkan 1.1 is not available" mean the graphics driver needs an update.
