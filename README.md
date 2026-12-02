# Code Three, a patch for Need for Speed: Hot Pursuit (2010)

## How to install (short version)

Quit the game first. The full details are under [Install](#install) and [Uninstall](#uninstall) below.

Steam Deck and Linux:

1. On the Deck, switch to Desktop Mode. Download the zip from the [Releases page](../../releases) and unpack it
   anywhere.
2. If you have never started the game, start it once from Steam and quit it. The script needs the game's Proton
   folder, and Steam makes it on the first start.
3. Open the unpacked folder in the file manager, right-click an empty place, select "Open Terminal Here", type
   `sh install.sh` and press Enter. It finds the game in every Steam library, the SD card included, and tells
   Proton to load the patch. You do not need a launch option.
4. Start the game from Steam. Open the settings with F1, or hold Back / View on the pad for a moment.
5. To uninstall, run `sh uninstall.sh` in the same folder.

Windows (not tested, see below):

1. Download the zip from the [Releases page](../../releases) and unpack the whole zip anywhere.
2. Double-click `install.bat`. It finds the game through Steam. If it cannot, it asks for the folder with
   `NFS11.exe`. If it cannot write into the game folder, right-click `install.bat` and select "Run as
   administrator".
3. Start the game from Steam. Open the settings with F1, or hold Back / View on the pad for a moment.
4. To uninstall, double-click `uninstall.bat`.

## What it is

Code Three is an unofficial patch for the Steam release of Need for Speed: Hot Pursuit (2010). It is one file,
`dinput8.dll`, which sits next to `NFS11.exe`, plus a settings file, `hp.conf`. It is not for Need for Speed: Hot
Pursuit Remastered (2020).

The patch never changes the game's files on disk. It changes the game only in memory while it runs. Remove
`dinput8.dll` and the game is as it shipped.

![The settings menu on a Steam Deck OLED](docs/img/menu.png)

I have tested it on Linux and the Steam Deck (Proton) only. The Windows install scripts are in the zip, but the
patch has never run on Windows. If you try it there, please report what happens (see
[Troubleshooting](#troubleshooting)).

What it does:

* Anti-aliasing: SMAA, or TAA (temporal anti-aliasing, which also calms shimmer on thin and far edges). The game
  has none of its own. The HUD stays sharp.
* HDR10 output with a calibration screen, switched on and off while the game runs (needs DXVK: Proton, the Steam
  Deck).
* Anisotropic texture filtering (16x by default): roads and ground stay sharp into the distance.
* Draw distance and detail distance, each up to 3 times the game's.
* Switches for motion blur, depth of field and the vignette (the darker picture corners).
* Skips the intro logos, the EA login that always fails now (the online servers are gone) and the Need for Speed
  World ad at start-up.
* Sound: your own engine louder against the rest, a mixer for the sound groups that have no slider in the game's
  options (rivals and cops, world, tyre squeal, road noise and more), clean output (loud moments are rounded off
  instead of crackling), and a choice of audio channels (stereo, 5.1, 7.1).
* Frame rate 75, 90 or 120 (experimental). The game then simulates and draws at that rate.
* A vsync switch.
* A settings menu inside the game: press F1, or hold Back / View on the pad.

It was tested with the Steam release of the game. You need your own copy.

## Install

Unpack the whole zip into a folder first. Quit the game before you install, update or uninstall.

The zip holds:

| File | What it is |
|---|---|
| `dinput8.dll` | the patch |
| `hp.conf.example` | the settings with their default values and a comment for each |
| `install.sh`, `uninstall.sh` | Linux and Steam Deck install script |
| `install.bat`, `install.ps1`, `uninstall.bat` | Windows install script (untested) |
| `README.md`, `LICENSE`, `THIRD_PARTY_NOTICES.md` | this guide, the licences |

### Steam Deck and Linux

1. On the Deck, switch to Desktop Mode.
2. Open the unpacked folder in the file manager. Right-click an empty place and select "Open Terminal Here".
3. Type `sh install.sh` and press Enter.

The script finds the game in every Steam library (SD card and Flatpak Steam too). It tells Proton to load the
patch, so you do not need a launch option.

If the game has never been started, its Proton folder does not exist yet. The script then says so. Start the game
once, quit it, and run the script again.

If Steam resets the game's Proton folder (another Proton version, or "delete compatibility data"), run the script
again. Or set this launch option instead (Steam > Need for Speed: Hot Pursuit > Properties > General > Launch
options):

    WINEDLLOVERRIDES="dinput8=n,b" %command%

### Windows

This has not been tested. Double-click `install.bat`. It finds the game through Steam. If it cannot, it asks for the
game folder (the folder with `NFS11.exe`). If it says it cannot write into the game folder, right-click
`install.bat` and select "Run as administrator".

On Windows the game uses Windows' own Direct3D 9. HDR and the vsync switch need DXVK, so there the picture stays
SDR and vsync stays on.

### What the scripts do

* They copy `dinput8.dll` and `hp.conf.example` next to `NFS11.exe`. If there is no `hp.conf` yet, they copy
  `hp.conf.example` to `hp.conf` too.
* Before they replace anything, they move it into `patch-backup/<date>` in the game folder. Another mod's
  `dinput8.dll` (a mod loader, for example) is moved there too, and the uninstall puts it back. That mod does not
  load while the patch is installed.
* Linux and Steam Deck: they set a DLL override for `NFS11.exe` in the game's Proton folder (`user.reg`, copied
  into `patch-backup` first).
* They stop if the game is running.
* They never change the game's own files or your saves. A second run changes nothing.

### Update

Run the install script of the new zip. Your `hp.conf` stays as it is. `hp.conf.example` next to it gets the new
version's defaults and comments; compare the two if you want. A setting that is missing from your file uses its
default.

### Install by hand

1. Find the game folder: Steam > Need for Speed: Hot Pursuit > Properties > Installed Files > Browse.
2. Copy `dinput8.dll` into it. Copy `hp.conf.example` into it and name the copy `hp.conf`.
3. Linux and Steam Deck only: set the launch option `WINEDLLOVERRIDES="dinput8=n,b" %command%`.

## Uninstall

* Steam Deck and Linux: open a terminal in the unpacked folder (as for the install) and type `sh uninstall.sh`.
  `sh install.sh --uninstall` does the same.
* Windows: double-click `uninstall.bat`.

It removes the patch's files and puts back what the install had moved away. Your settings file goes into
`patch-backup/<date>-uninstall`. It does not touch your saves or the `patch-backup` folder. If you set the launch
option, remove it in Steam.

By hand: delete `dinput8.dll`, `hp.conf`, `hp.conf.example`, `hp-patch.log` and `hp-patch.prev.log` from the game folder, and remove
the launch option.

## Settings in the game

Open the settings with F1, or hold Back / View on the pad for 0.7 seconds. Up / down selects a row, left / right
changes it. LB / RB (Page Up / Page Down, or Tab) turn the tab. X (Delete) sets the row back to its default.
A (Enter) flips a switch or opens the HDR calibration. B (Esc) closes the menu. A line under the rows says what the
selected row does.

The tabs are GRAPHICS, HDR, SOUND and GAME. Every change goes into `hp.conf` at once and most take effect at once.
A row marked NEXT START or NEEDS RESTART takes effect the next time you start the game.

## Settings file

`hp.conf` is a text file next to `dinput8.dll`. Each line is `key = value`. A line that starts with `#` is a
comment. A missing key uses its default, and without `hp.conf` every setting has its default. `hp.conf.example` has
a comment for every key. Below is the short list.

### Graphics

| Key | Default | What it does |
|---|---|---|
| `aa` | `off` | Anti-aliasing: `off`, `smaa`, `taa`. SMAA smooths edges in each frame. TAA also removes shimmer on thin and far edges; the picture is a little softer, and fast objects can leave short trails. |
| `smaa_preset` | `high` | With SMAA: `low`, `medium`, `high`, `ultra`. |
| `smaa_edges` | `luma` | With SMAA: `luma` (brightness) or `color` (also finds edges between colours of the same brightness). |
| `taa_sharpen` | `0.1` | With TAA: sharpening after it, 0 (off) to 1. |
| `taa_lod_bias` | `0` | With TAA: sharper textures, -2 to 0 (0 = the game's). Too much can shimmer. |
| `taa_jitter` | `1` | With TAA: how far each frame is shifted, 0.25 to 1. Less calms edges in motion, but smooths less. |
| `taa_reject` | `0.5` | With TAA: where there is no usable last picture (a car moving against the camera, the strip behind a passing pole), how much of the raw frame is shown, 0.1 to 1. 1 shakes a little; lower is calmer and a little softer. |
| `taa_mask` | `true` | With TAA: keeps the game's motion blur steady at the outline of cars. `false` = the outline of your car can flicker at speed with motion blur on. |
| `taa_luma` | `1` | With TAA: how frames are mixed. `1` = bright pixels weigh less (calmer glints), `0` = plain mean, `2` = mean in linear light (thin bright lines keep their strength). |
| `taa_post_depth` | `false` | With TAA, experimental: the game's motion blur, heat haze and depth of field read a depth picture without TAA's shift. Try it if edges of near things against far ones flicker at speed. |
| `anisotropy` | `16` | Texture filtering: `1` (off), `2`, `4`, `8`, `16`. |
| `draw_distance` | `1` | Things are drawn up to N times further away before they disappear (1 = the game's, up to 3). Roadside bushes and grass go up to 2 times. Only what the game has loaded can show. |
| `lod_distance` | `1` | Cars, trees and buildings keep their full detail N times further away (1 = the game's, up to 3). |
| `motion_blur` | `true` | `false` = no motion blur. |
| `depth_of_field` | `true` | `false` = far and near things stay sharp in the cameras that blur them. |
| `vignette` | `1` | The darker picture corners: 0 (off) to 1 (the game's). |

### HDR

HDR needs DXVK (Proton on Linux and the Steam Deck) and a screen in HDR mode. On the Steam Deck OLED: Game Mode
with HDR on. With Windows' own Direct3D 9 the picture stays SDR. The HUD and menus keep their own steady white.

| Key | Default | What it does |
|---|---|---|
| `hdr` | `false` | `true` = HDR output. Switches at once from the menu. |
| `hdr_ready` | `true` | The picture is prepared for HDR from the start, so HDR can be switched while the game runs. With HDR off the picture is the same as without it. `false` (with `hdr = false`) = the game's own picture buffer. |
| `hdr_peak` | `0` | Your screen's peak brightness in nits. `0` = what the screen reports, else 1000. |
| `hdr_paper_white` | `240` (Steam Deck `200`) | Brightness of the game's normal white, in nits. |
| `hdr_hud` | `0` | Brightness of the HUD and menus in nits. `0` = 0.8 x paper white. |
| `hdr_highlights` | `0.5` | How far the brightest parts reach toward the peak: 0 (not at all) to 1 (all the way). |
| `hdr_shadows` | `1` | Darker shadows below mid grey: `1` (off), `1.05`, `1.1`, `1.2`. |
| `hdr_frame_limit` | `1` | On bright frames (a takedown's flash, snow), the frame's mean light at most, in paper whites. `0` = no limit. |
| `hdr_trust` | `0.25` | When something covers most of the picture (a takedown camera's flash, a pause screen), the share of the screen it may cover with the highlights still in full. They fade out above it. `1` = never fade. |

The menu's HDR tab also has CALIBRATION, a test screen for the peak brightness and paper white.

### Sound

| Key | Default | What it does |
|---|---|---|
| `engine_volume` | `0` | Your own engine louder against rivals, cops and world sounds, in dB (0 to 12). Half of it raises the engine, half lowers the others. Music does not change. |
| `mix_rivals` | `0` | The other racers and the cops, in dB (-24 to 12; the menu goes from -12 to +6). |
| `mix_dominant` | `0` | The world sounds the game puts in front of the rest, in dB. |
| `mix_world` | `0` | Traffic, pass-bys, wind and everything else in the world, in dB. |
| `mix_skids` | `0` | Tyre squeal (skids, drifts, braking), in dB. |
| `mix_surfaces` | `0` | Road and surface noise, in dB. |
| `audio_headroom` | `3` | CLEAN SOUND: the game's mix goes into its final limiter this many dB lower (0 to 9), and the patch adds it back with a soft knee that never clips. Loud moments round off instead of crackling. `0` = the game's output untouched. |
| `audio_channels` | `0` | Output channels: `0` (the most the sound device accepts), `2`, `4`, `6`, `8`. Try `2` when the engine or voices are quiet or crackle on stereo speakers or headphones. Next start. |

The game turns your engine and the world down while rivals, dominant sounds and skids are loud, so lowering those
also makes your engine easier to hear. The game's own volume sliders keep working.

### Game

| Key | Default | What it does |
|---|---|---|
| `skip_startup` | `true` | Skips the logos, the failing EA login and the Need for Speed World ad at start-up. You still press START on the title screen and A on the save notice. |
| `fps` | `60` | Experimental: `60` (the game's), `75`, `90`, `120`. The game runs and draws at this rate. Next start. See below. |
| `vsync` | `true` | `false` = each frame goes to the screen at once (less delay from the pad to the picture); now and then a frame is skipped or shown twice. Switches at once from the menu. Needs DXVK; Windows' own Direct3D 9 keeps vsync on. |

Frame rates above 60 are experimental. The screen must run at the same refresh rate as `fps`. On the Steam Deck,
set the refresh rate in the quick access menu (Performance) and turn the frame limit off; the LCD Deck runs at 60 Hz
only. On a slower screen the frames hold one and two steps of the game in turn and everything that moves shakes.
The log then says `[fps] uneven motion` and the menu's FRAME RATE row shows the rate the screen shows. Not every part
of the game has been checked at the higher rates: if something plays differently than at 60, set `fps = 60` and
report it.

### For testing and diagnosis

These are off by default. You only need them when you report a problem, or when asked.

| Key | What it does |
|---|---|
| `hdr_log` | `true` = logs the HDR measure of the frame twice a second. |
| `audio_log` | `true` = logs the sound output set-up and its queue every 5 seconds. |
| `taa_debug` | With TAA: `1` the reprojected last picture alone, `2` the shift without TAA (the shimmer it removes), `3` a motion view, `4` the game's motion blur mask. `0` = off. |
| `test_aids`, `hdr_force`, `hook_test`, `hsm_trace`, `render_probe` | Tools for developing the patch. Leave them out. |

## Known limits

* Windows has never been tested. Only Linux and the Steam Deck (Proton) were.
* Need for Speed: Hot Pursuit Remastered is not supported.
* HDR and the vsync switch need DXVK (Proton). With Windows' own Direct3D 9 there is no HDR and vsync stays on.
* Frame rates above 60 are experimental and need a screen at the same refresh rate.
* On a 16:10 screen such as the Steam Deck's, races fill the screen, but the game's own menus keep their 16:9 shape
  with black bars above and below. The patch does not change the menus' shape or the field of view.
* TAA is a little softer than no anti-aliasing, and fast objects can leave short trails. Grass and leaves can still
  flicker a little.
* `skip_startup` does not press START on the title screen or A on the save notice for you.

## Troubleshooting

* Nothing changes in the game: check that `dinput8.dll` is next to `NFS11.exe`. On Linux / Steam Deck, run
  `sh install.sh` again or set the launch option. The patch writes `hp-patch.log` next to the DLL. If that file is
  not there, the DLL was not loaded.
* Everything that moves shakes, or the picture buzzes: the screen does not run at the `fps` rate. Set the screen to
  the same rate, or set `fps = 60`.
* HDR does nothing: on the Steam Deck it works in Game Mode with HDR on for the display. On Windows it needs DXVK.
* Your engine is quiet, or the sound crackles: raise ENGINE VOLUME, keep CLEAN SOUND on, or try AUDIO CHANNELS
  STEREO (`audio_channels = 2`, next start).
* The menu does not open with the pad: hold Back / View for a moment (a short press does nothing). F1 always works.
* A setting says NEXT START or NEEDS RESTART: quit and start the game again.
* Your settings seem gone after an update: the installer keeps your `hp.conf`. After an uninstall, it is in the
  newest `patch-backup` folder.

When you report a problem, send `hp-patch.log` from the game folder. Each start of the game begins a new log, and
the one before is kept as `hp-patch.prev.log`. The best log: start the game, make the problem happen, quit, and send
`hp-patch.log` (if you started the game again since, send `hp-patch.prev.log`). Say which system (Steam Deck LCD or OLED, other Linux, Windows), which GPU, which Proton version,
and your `fps` and `aa` settings. The log writes `<user>` in place of the user name in folder paths.

## Release notes

### 2026-12-02: 1.0.0 (first release)

Picture

* SMAA and TAA anti-aliasing (the HUD stays sharp).
* HDR10 output with calibration, switched while the game runs (DXVK).
* Anisotropic texture filtering.
* Draw distance and detail distance, up to 3 times the game's.
* Switches for motion blur, depth of field and the vignette.

Sound

* Your own engine louder against the rest.
* A mixer for rivals and cops, dominant sounds, world, tyre squeal and road noise.
* Clean output: loud moments round off instead of crackling.
* A choice of output channels.

Game

* Skips the logos, the failing EA login and the Need for Speed World ad at start-up.
* Frame rate 75, 90 or 120 (experimental).
* A vsync switch.

Comfort

* A settings menu in the game (F1, or hold Back / View).
* Install and uninstall scripts for Linux / Steam Deck and Windows (Windows untested).

## Licence and credits

The patch's own code is under the MIT licence (`LICENSE`). It contains no part of the game. See
`THIRD_PARTY_NOTICES.md` for SMAA, stb_truetype, the typefaces Russo One and Electrolize, and the other parts this
patch uses.

The SMAA, TAA and HDR code started from my patch for Split/Second,
[Back on Air](https://github.com/xenophobentx/back-on-air).

Code Three is an unofficial fan project. It is not affiliated with or endorsed by Electronic Arts or Criterion
Games. Need for Speed is a trademark of Electronic Arts. You need your own copy of the game.
