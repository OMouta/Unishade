---
title: The menu
description: Open the menu over the game, change effects and presets, compare and take screenshots.
order: 3
---

Click into the game and press **Home**, or **Cmd+Shift+U** on a Mac. Press it again, or **Escape**, to go back to playing.

![The menu over a game](./images/in-game.jpg)

Drag the menu to move it, or to a side of the game to dock it there. Drag its corner to make everything bigger or smaller.

## Effects

Each tile is one effect of the preset.

- Click a tile for its settings.
- Click the dot in its corner to turn it off or on.
- Drag a tile to change the order effects run in.

The round button with the ring turns every effect off and on.

![The settings of Curves](./images/effect-settings.png)

Drag a bar to change a value, or double-click it to type one. Right-click resets it. **Remove** takes the effect out of the preset.

**Add effect** lists every installed effect. Search, or pick a pack, and click **+**.

![Searching for bloom in Add an effect](./images/add-effect.png)

## Presets

Click the preset's name to see every preset, or use the arrows beside it to step through them. Each game starts with the preset you left it on.

![The presets list](./images/presets.png)

**New preset** starts with every effect off, and **New preset from this one** starts from a copy. The **...** on a preset duplicates, renames, moves or deletes it. Switch to another preset first to rename, move or delete the one in use.

Changes save as you make them. To try changes first, turn off **Save changes automatically** in the menu's settings, then save or discard them yourself.

People share presets on [Discord](links:discord). **Open folder** shows where to put them.

## Compare

Hold **Hold to compare**, or hold **F7** in the game, to see the game without effects.

## Screenshots

The camera button opens the screenshot's settings. **Take screenshot** saves one, without the menu in it, to `Unishade` in your pictures folder. On Windows and macOS, **Copy** puts it on the clipboard instead.

**With effects** and **Without effects** pick what it shows. With both on, it holds the same moment twice, and **Both** puts the two side by side in one picture or in a picture each.

## Debug info

The button with the pulse line shows or hides the [debug info](/docs/games/#performance). It starts at the top right of the game.

While the menu is open, drag the bar along its top to move it, and its corner to make the text bigger or smaller. **Copy** puts every number on the clipboard as text, to paste into a message or a bug report.

**Save CSV** saves a row for each frame shown lately to a file named `Unishade frames` with the date and time, in Unishade's data folder, which **Settings > About > Data folder** opens. A row says when the frame was shown, which of the game's frames it holds, how many milliseconds Unishade worked on it, how old the game's picture was, and how many milliseconds the graphics card worked on each effect. The file holds up to 14,400 frames, a minute at 240 frames a second, from when the debug info was turned on.

Each line has a dot that hides it, and dragging a line changes the order. The hidden lines are listed under the others while the menu is open. Click one to show it again. Some start hidden: each effect's time on the graphics card, the frame rate limit, the display's refresh rate, the upscaling, whether the game's picture stays on the graphics card, and two graphs, of the frame rates over the last minute and of the last frames' times.

## Look

The sliders button opens the menu's settings, where **Menu** sets the menu's opacity, a light or dark theme and smaller tiles.

The buttons are at the menu's bottom, or at its top while the menu is in the top part of the game. **Buttons** keeps them at the **Top** or the **Bottom** wherever you move the menu.

![The Menu tab](./images/menu-settings.png)

## Shortcuts

| Does | Windows and Linux | macOS |
| --- | --- | --- |
| Opens and closes the menu | Home | Cmd+Shift+U |
| Turns effects on or off | Ctrl+F8 | Ctrl+Cmd+O |
| Shows the game without effects while held | F7 | Cmd+Shift+C |
| Saves a screenshot | Ctrl+F9 | Cmd+Shift+P |
| Saves a before and after screenshot | Ctrl+F10 | Cmd+Shift+B |
| Next preset | Ctrl+PageDown | Cmd+Shift+Right |
| Previous preset | Ctrl+PageUp | Cmd+Shift+Left |
| Shows or hides [debug info](/docs/games/#performance) | Not set | Not set |

To change one, open **Settings > Shortcuts**, click it and press the keys you want. The **×** leaves it without keys.

![Settings > Shortcuts](./images/shortcuts.png)

The shortcut that turns effects on or off works everywhere while Unishade runs. The others only work while the game or the menu is in front, so other programs keep those keys.
