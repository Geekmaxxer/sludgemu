# In-game overlay

An optional HUD drawn over the game by the emulator itself. It is off by default and does
nothing until you turn it on.

## Turning it on

| Input | Effect |
|---|---|
| `SLUDGE_OVERLAY=1` environment variable | HUD shown from the first frame |
| `Insert` | show or hide the HUD |
| `Home` | open or close the settings panel |
| `F11` / `Alt+Enter` | fullscreen (existing window behaviour) |
| `F12` | debugger frame capture (existing behaviour) |

In HUD mode the mouse stays entirely the game's. With the panel open, mouse clicks go to the
panel instead of the game; keyboard input still goes to the game.

## What's on it

- The sludgemu icon, FPS and average frame time, from the game's presents
- A frametime graph
- RAM (this process) and VRAM usage/budget
- Streaming rate (DirectStorage requests and data per second)

Frame generation is shown as not available: the emulator's upscalers (FSR/DLSS) do not
generate frames, so there is no generated-FPS number to display.

The panel (`Home`) also has: opacity, UI scale, which sections to show, and buttons for
fullscreen and hiding the overlay. Settings apply immediately and are not saved between runs.

## Files it needs

Next to `sludgemu.exe` (the build puts them there; keep them when redistributing):

- `assets/fonts/Inter-Regular.ttf`, `Inter-SemiBold.ttf` (Medium is no longer loaded)
- `assets/fonts/LICENSE.txt` (Inter, SIL Open Font License 1.1)
- `assets/licenses/imgui-LICENSE.txt` (Dear ImGui, MIT)
- `assets/licenses/implot-LICENSE.txt` (ImPlot, MIT)

If a font file is missing, the HUD falls back to a built-in font and the log says so.
