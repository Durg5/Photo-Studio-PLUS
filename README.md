# Photo Studio PLUS

A photo mode extension, built as an `.asi` plugin for the VISE mod framework (C++20, CMake).
It adds long exposures, a free studio camera, super resolution and better output to the
game's own photo mode, inside the game's own menu.

> **Please read before using**
>
> - **This mod may be clunky.** It works in my testing, but there will be situations I never
>   tested that may crash or freeze your game. **Save your game before taking photos** when
>   you can (you can't save during missions, so be careful there).
> - **Made for a controller.** It was developed almost entirely with an Xbox-style
>   controller and may not be very keyboard friendly. PlayStation controllers are untested.
> - **No Photo Studio during cutscenes.**
> - **Forks over issues, please.** I have no idea what I'm doing on GitHub, and I relied
>   heavily on Claude and other AI agents to build this. If you know what you're doing, the
>   project would benefit a lot from you forking it and carrying development on. You are
>   free to change and share it, as long as it stays free and credited (see [License](#license)).

## Features

- **Shutter speeds from 1/8000 s to 8 s.** For a slow shutter the world keeps running for
  the exposure time and every frame is averaged into one picture: light trails, motion blur,
  moving traffic. Works on foot and in vehicles. Shutters under 1 ms freeze the moment as a
  still frame.
- **Follow player.** During a long exposure the camera rides along with the player, so the
  player stays sharp while the scene streaks past. Afterwards the camera stays with the
  player.
- **Super resolution.** Sub-pixel camera shifts are joined into a picture up to 4x the screen
  size.
- **Studio camera and shot camera.** A free camera with photo-mode style controls, plus a
  camera you can lock in place and take the photo from. Photo mode's Aperture, Focus
  Distance and Depth of Field work on the Studio camera too.
- **Autofocus.** Click the left stick (L3) and the focus jumps to your character. It
  replaces photo mode's own Reset Camera, whose prompt now reads "Autofocus".
- **PNG, JPG and DNG (RAW) output.** Each PNG and JPG records its settings and outcome
  (exposure, frames, super resolution, camera, and so on) inside the file.

## How it works

Open the game's photo mode as usual. Photo Studio PLUS lives inside it.

### Options: the Overlays tab

The camera controls and options are extra rows at the bottom of photo mode's **Overlays**
tab:

| Row | Values |
|---|---|
| Studio Camera | Which camera you look through: Game, Studio or Shot |
| Save as | PNG, JPG, RAW + PNG, RAW + JPG or RAW only |
| Exposure | Off, or a shutter time from 1/8000 s to 8 s |
| Shot Camera | Not set or Locked |
| Super Resolution | Off, 2x, 3x or 4x |
| Follow Player | Off or On: the camera rides along with the player during a long exposure |
| Motion Blur in Shots | Game, Off or a strength in % |

Settings are remembered between sessions.

### Live info: the top-right corner

The label in the top-right corner shows, live, which camera you are looking through,
whether a shot camera is locked, the exposure time and the output format. It also shows
short notices, for example when a setting can't be used for the shot you're taking.

### Taking a photo

Use photo mode's own capture button. With a long exposure the game runs for the exposure
time (the view moves, then pauses again) and the photo is saved when it's done. Don't
touch anything until photo mode is back.

### Controller controls

On an Xbox-style controller. **L3** and **R3** mean pressing the left or right stick down
until it clicks. "Hold R3 + ..." means keep the right stick pressed in while you press the
other button. While R3 is held, the d-pad and bumpers don't move photo mode's menu.

**Any camera**

| Control | Does |
|---|---|
| L3 (click the left stick, tap) | Autofocus: set Focus Distance to your character (in place of photo mode's Reset Camera) |
| L3 + R3 (click both sticks, tap) | Switch between the game's camera and the Studio camera |
| L3 + R3 (click both sticks, hold) | Lock the shot camera where you're looking; hold again to unlock |
| Hold R3 + RB / LB | Change the output format (PNG, JPG, RAW + PNG) |
| Photo mode's capture button | Take the photo |

**Studio camera only**

| Control | Does |
|---|---|
| Left stick | Up/down: move toward / away from what the camera looks at. Left/right: slide sideways |
| Right stick | Look around |
| RT / LT | Zoom in / out (field of view 1° to 130°; the harder you pull, the faster it zooms) |
| Hold R3 + left stick up/down | Rise / lower |
| Hold R3 + d-pad up / down | Move faster / slower (each press doubles or halves) |
| Hold R3 + d-pad right / left | Longer / shorter exposure |

Everything above can also be set from the rows in the Overlays tab, except camera speed.

### Known issues

- After an autofocus, photo mode's Focus Distance row may still show its old distance, and
  changing another camera setting (Aperture, for example) can put the focus back to the
  row's value. Press L3 again, or set Focus Distance on the row.

### Extra settings

`plugins\PhotoStudioPlus.ini` holds the settings. A few have no menu row:

| Setting | Under | Default | Does |
|---|---|---|---|
| `exposure_fps` | `[photo]` | `240` | Frames per second of game time in a long exposure (30 to 480): higher gives smoother light trails but takes longer |
| `exposure_fps_vehicle` | `[photo]` | `120` | The same while in a vehicle (the lower of the two is used) |
| `sr_sharpen` | `[photo]` | `60` | Sharpening of super resolution stills, in percent (0 = off); long exposures are not sharpened |
| `sr_fresh_frames` | `[photo]` | `0` | `1` renders every super resolution frame without the upscaler's history (faster, softer) |
| `debug` | `[debug]` | `0` | `1` writes detailed diagnostics to `vise.log` (for bug hunting) |

### Where photos go

Photos are saved in the runner's own `screenshots` folder (in its data directory), next to
its screenshots. If that folder can't be found they go to `Pictures\Photo Studio PLUS`.

## Installing

Photo Studio PLUS is a VISE plugin, so VISE must be installed in your runner first.

1. **Install VISE** (skip if you already have it; a `vise_core.dll` beside your runner's
   `.exe` means it is installed):
   - if your runner's launcher has a **Mods > VISE** section, install VISE from there, or
   - download `VISE-Runner-Bundle-*-windows-x64.zip` from the
     [VISE releases](https://github.com/letilav0/VISE/releases/latest), extract it and run
     its `Install-VISE.cmd`. Tested with VISE 0.8.
2. **Install Photo Studio PLUS.** Download the latest `PhotoStudioPlus-v*.zip` from this
   repository's releases, extract it, and double-click `Install-PhotoStudioPlus.cmd`. Paste
   your runner folder (the folder that holds the runner's `.exe`) when it asks. It checks
   that VISE is there, copies the plugin into `plugins`, and keeps the version it replaces as
   `PhotoStudioPlus.asi.bak`.

   Or by hand: copy `PhotoStudioPlus.asi` into the `plugins` folder beside the runner's
   `.exe`.
3. **Start the game** and open photo mode. The Photo Studio rows are at the bottom of the
   Overlays tab.

To remove it: `Install-PhotoStudioPlus.cmd /uninstall "<runner folder>"`. Your photos and VISE
stay.

## Updates

There are no automatic updates. **Star or watch this repository** (Watch > Custom >
Releases) to hear about new versions, then download the new zip and run the installer
again. It keeps the version it replaces as `PhotoStudioPlus.asi.bak`.

## Building

Requirements: Windows x64, Visual Studio 2022 (MSVC) or clang-cl, CMake 3.24+, and a VISE
source tree for the SDK.

```powershell
# once: install the VISE SDK package into .deps/
scripts/bootstrap-vise-sdk.ps1 -ViseSource <path to the VISE source tree>

# configure, build and stage
scripts/build.ps1
```

`build.ps1` stages `PhotoStudioPlus.asi` into the plugin folder named by `PSP_STAGE_DIR`, or
by a one-line `stage.local.txt` in the repository root (gitignored). Use `-NoStage` to only
build.

### Making a release

1. Raise `VERSION` in `CMakeLists.txt` and build.
2. Run `scripts/package.ps1`. It writes `dist/PhotoStudioPlus-v<version>.zip` (the plugin,
   the installer, README and LICENSE).
3. Create a GitHub release tagged `v<version>` and attach the zip.

## License

[CC BY-NC-SA 4.0](LICENSE). You can use, change and share this mod, including your own
changed versions, **for free**, as long as you credit the original (Photo Studio PLUS by
Durg5, with a link here) and keep your version under the same license. **Selling it, or any
version of it, is not allowed.** Photos you take with it are yours.

## Disclaimer

An unofficial, fan-made project. It is not affiliated with or endorsed by any game publisher
or developer. No game files or assets are included.
