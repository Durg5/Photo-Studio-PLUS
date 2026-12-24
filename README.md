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
>   controller. PlayStation controllers and keyboard/mouse work too, but are less tested.
> - **Cutscenes are new.** Photo mode's camera and lens settings and the Studio camera now work
>   in cutscenes. That is confirmed in two cutscenes so far, one of them fully locked down. A
>   long exposure works in one too: the scene slows down to match the exposure you set. That is
>   confirmed in one cutscene. Save first.
> - **Forks over issues, please.** I have no idea what I'm doing on GitHub, and I relied
>   heavily on Claude and other AI agents to build this. If you know what you're doing, the
>   project would benefit a lot from you forking it and carrying development on. You are
>   free to change and share it, as long as it stays free and credited (see [License](#license)).

## Features

- **Shutter speeds from 1/8000 s to 8 s.** For a slow shutter the world keeps running for
  the exposure time and every frame is averaged into one picture: light trails, motion blur,
  moving traffic. Works in vehicles; on foot it is still buggy (see [Known issues](#known-issues)). Shutters under 1 ms freeze the moment as a
  still frame.
- **Follow player.** During a long exposure the camera rides along with the player, so the
  player stays sharp while the scene streaks past. Afterwards the camera stays with the
  player.
- **Super resolution.** Sub-pixel camera shifts are joined into a picture up to 4x the screen
  size.
  Lights that change while the frames are taken no longer leave a fine grid, and sharpening
  now undoes the known blur of the joining. For the most real detail, run the game at a
  higher resolution (4K if your display has it) with 2x, rather than 1080p with 4x. New, not
  yet confirmed in the game.
- **Sharper stills at screen size.** With Super Resolution off, a still keeps its smooth edges
  without the slight softness it had. New, not yet confirmed in the game.
- **Studio camera and shot camera.** A free camera with photo-mode style controls, plus a
  camera you can lock in place and take the photo from. Photo mode's Aperture, Focus
  Distance and Depth of Field work on the Studio camera too.
- **Wider lens sliders.** Focus Distance reaches 1000 m instead of 20 m, with fine steps up
  close, and Aperture opens to f/1.0, so a long lens can blur the background far away.
- **Autofocus.** Click the left stick (L3) and the focus jumps to your character. It
  replaces photo mode's own Reset Camera, whose prompt now reads "Autofocus".
- **PNG, JPG and DNG (RAW) output.** Each PNG and JPG records its settings and outcome
  (exposure, frames, super resolution, camera, and so on) inside the file.
- **True brightness by itself.** Each photo measures what white is on your display at that
  moment, so photos match the screen in SDR and HDR with nothing to set. New, not yet
  confirmed in the game.
- **HDR photos.** When the game runs in HDR, each PNG or JPG gets an HDR copy beside it
  (.jxr, the format Windows uses for HDR screenshots). The PNG or JPG itself is fitted into
  normal brightness without washing out the highlights. It switches by itself.
- **Steady exposure.** The game no longer brightens or darkens the scene by itself while photo
  mode is open, so the exposure slider keeps its effect.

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

### Controls

The Studio reads the game's own input, so any controller that works in the game should work
here, and so do the keyboard and mouse with the keys you have bound in your runner. The
tables use Xbox names; [the list below](#playstation-and-keyboard-names) gives the
PlayStation and keyboard ones. PlayStation controllers and keyboard/mouse are new; players
report that they work. If something doesn't react, please send your `vise.log`.

**L3** and **R3** mean pressing the left or right stick down until it clicks. "Hold R3 + ..."
means keep the right stick pressed in while you press the other button. While R3 is held, the d-pad and bumpers don't move photo mode's menu.

**Any camera**

| Control | Does |
|---|---|
| L3 (click the left stick, tap) | Autofocus: set Focus Distance to your character (in place of photo mode's Reset Camera) |
| L3 + R3 (click both sticks, tap) | Switch between the game's camera and the Studio camera |
| L3 + R3 (click both sticks, hold) | Lock the shot camera where you're looking; hold again to unlock |
| Hold R3 + RB / LB | Change the output format (all five, in the order of the Save as row) |
| Photo mode's capture button | Take the photo |
| Hold R3 + View, or Page Down on the keyboard | Open or close the settings menu |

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

#### Settings menu

Every setting in one panel over photo mode, changed while you look at the scene. Open it with
**Page Down**, or hold **R3** and press **View**. D-pad up/down picks a setting, left/right
changes it, LB / RB turns the page, X puts the default back, B closes it. While it is open it
holds the controller, keyboard and mouse: neither the camera nor photo mode's own menu moves.
Close it to take the photo. The key can be changed: `key` under `[overlay]` in the settings
file, or Menu Key on the menu's last page.

#### Photo looks

The **Look** row on the settings menu's first page gives the picture film-style colours, seen
live and saved in your photos: Warm Film, Cool Film, Teal and Orange, Golden Hour, Neon Night,
Vivid, Faded, Black and White, and Noir. **Look Strength** turns it down. Photo mode's own
filters and sliders should still work on top, and the look ends when photo mode closes (new, not
yet tested in game).

My Look 1, 2 and 3 are yours: edit `plugins\PhotoStudioPlus-looks.ini` (written with examples
at the first start) while the game runs, save it, and the picture follows within a second.

#### PlayStation and keyboard names

The keys are the usual defaults of a runner that maps the keyboard to controller buttons.
If you changed yours, use the key you bound to that button.

| In the tables | PlayStation | Keyboard and mouse |
|---|---|---|
| L3 | L3 | Ctrl |
| R3 | R3 | C or middle mouse button |
| L3 + R3 | L3 + R3 | Caps Lock (both at once), or Ctrl + C |
| LB / RB | L1 / R1 | Tab / Q |
| A / B / X | Cross / Circle / Square | Enter / Backspace / Space |
| View | Create / Share | V |
| LT / RT | L2 / R2 | Right / left mouse button |
| D-pad | D-pad | Arrow keys |
| Left stick | Left stick | W A S D |
| Right stick | Right stick | I J K L, or hold Alt and move the mouse |

For example, a longer exposure is "hold R3 + d-pad right": hold C and press the right arrow.

### Known issues

- **Long exposures on foot are buggy.** If your character is moving, the hair stays behind while
  the body moves on, and it can end up over the face. It stays wrong for further photos until you
  leave photo mode and open it again. No setting fixes this yet.
- After an autofocus, photo mode's Focus Distance row still shows its old distance until you
  press left or right on it. The focus itself is right, and the row then carries on from it.

### Extra settings

All settings are in the settings menu and in `plugins\PhotoStudioPlus.ini`. The file can be
edited while the game runs: save it, and the change is picked up within a second. Most changes
count from the next photo. `focus_max_m` and `aperture_min_x10` count from the next time photo
mode opens, and `world_pool_percent` needs a game restart.

These have no row in photo mode's own menu:

| Setting | Under | Default | Does |
|---|---|---|---|
| `exposure_fps` | `[photo]` | `240` | Frames per second of game time in a long exposure (30 to 480): higher gives smoother light trails but takes longer |
| `exposure_fps_vehicle` | `[photo]` | `120` | The same while in a vehicle (the lower of the two is used) |
| `vehicle_real_time` | `[photo]` | `0` | `1` = in a vehicle, exposures from 1/8 s run at the game's normal speed with its own hair and motion blur, and every frame shown is kept (untested in game) |
| `focus_max_m` | `[studio]` | `1000` | Farthest distance on the Focus Distance slider, in metres (21 to 5000); `0` = photo mode's own slider, up to 20 m |
| `aperture_min_x10` | `[studio]` | `10` | Lowest f-number on the Aperture slider, times ten (5 to 100, so `10` is f/1.0); `0` = photo mode's own |
| `hold_exposure` | `[photo]` | `1` | The game's automatic exposure stands still while photo mode is open (0 = the game adapts as usual) |
| `hdr_photos` | `[photo]` | `1` | Saves an HDR copy (.jxr) beside each PNG or JPG while the game runs in HDR |
| `look` | `[photo]` | `0` | The photo look by number: `0` = off, 1 to 9 = the built-in looks in the menu's order, 10 to 12 = your own |
| `look_strength` | `[photo]` | `100` | How strongly the look colours the picture, in percent (10 to 100) |
| `sr_sharpen` | `[photo]` | `60` | Sharpening of super resolution photos, in percent (0 = off); in a long exposure only the parts that stand still are sharpened |
| `sr_fresh_frames` | `[photo]` | `0` | `1` renders every super resolution frame without the upscaler's history (faster, softer) |
| `tele_zoom_limit` | `[streaming]` | `6` | How much a long lens may raise the detail the game loads (1 to 30). Lenses up to about 150 mm are unaffected; higher keeps very long lenses sharper but uses more video memory, and it drops by itself when video memory is nearly full or the game runs out of its own texture memory. `0` = no limit |
| `exposure_preroll_ms` | `[photo]` | `0` | How long the world runs before a long exposure starts, so hair and cloth settle, in milliseconds (0 to 2000). Only applies when `freeze_all_hair` is `0`; otherwise the photo starts at the moment you framed |
| `world_pool_percent` | `[pools]` | `0` | Room the game sets aside for the world at startup, in percent of its own (100 to 500); `0` = automatic. Needs a game restart |
| `key` | `[overlay]` | `PageDown` | Keyboard key of the settings menu, for example `F4`; `Off` = none |
| `hide_vise_notice` | `[overlay]` | `1` | Takes VISE's update notice off the screen 30 seconds after loading, so it does not end up in photos. It is back at the next start |
| `debug` | `[debug]` | `0` | `1` writes detailed diagnostics to `vise.log` (for bug hunting) |
| `super_debug` | `[debug]` | `0` | `1` records everything about each photo in a `Super debug` folder beside your photos (for bug hunting; it costs speed and disk space, so leave it off otherwise) |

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
     its `Install-VISE.cmd`. Tested with VISE 0.8 and 0.9.9;
     the settings menu looks sharper from VISE 0.9 on.
2. **Install Photo Studio PLUS.** Download the latest `PhotoStudioPlus-v*.zip` from this
   repository's releases, extract it, and double-click `Install-PhotoStudioPlus.cmd`. Paste
   your runner folder (the folder that holds the runner's `.exe`) when it asks. It checks
   that VISE is there, copies the plugin into `plugins`, and keeps the version it replaces as
   `PhotoStudioPlus.asi.bak`.

   Or by hand: download just `PhotoStudioPlus.asi` from the same release and put it in the
   `plugins` folder beside the runner's `.exe`, replacing the old one.
3. **Start the game** and open photo mode. The Photo Studio rows are at the bottom of the
   Overlays tab.

To remove it: `Install-PhotoStudioPlus.cmd /uninstall "<runner folder>"`. Your photos,
your settings and VISE stay.

## Updates

There are no automatic updates. **Star or watch this repository** (Watch > Custom >
Releases) to hear about new versions, then download the new zip and run the installer
again, or replace `PhotoStudioPlus.asi` by hand. The installer keeps the version it replaces as
`PhotoStudioPlus.asi.bak`.

Your settings survive an update: no download contains a settings file.
The first time a new version runs, it adds its new settings to your `PhotoStudioPlus.ini`,
switched off, and sets `version` under `[plugin]`. Your own values and notes stay as they
are, and the file from before is kept as `PhotoStudioPlus.ini.bak`.

## Building

Requirements: Windows x64, Visual Studio 2026 with the C++ tools (MSVC, or clang-cl if LLVM
is installed too), and a VISE source tree for the SDK. The CMake that comes with Visual Studio
is enough.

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

1. Raise `VERSION` in `CMakeLists.txt`.
2. Run `scripts/package.ps1`. It builds, tests the installer (fresh install, update over
   existing settings, uninstall) and writes two files to `dist/v<version>/`:
   `PhotoStudioPlus.asi` on its own, and `PhotoStudioPlus-v<version>.zip` (the plugin, the
   installer, README and LICENSE).
3. Create a GitHub release tagged `v<version>` and attach both files.

## License

[CC BY-NC-SA 4.0](LICENSE). You can use, change and share this mod, including your own
changed versions, **for free**, as long as you credit the original (Photo Studio PLUS by
Durg5, with a link here) and keep your version under the same license. **Selling it, or any
version of it, is not allowed.** Photos you take with it are yours.

## Disclaimer

An unofficial, fan-made project. It is not affiliated with or endorsed by any game publisher
or developer. No game files or assets are included.
