# Changelog

All notable changes of this fork compared to
[giang17/wine](https://github.com/giang17/wine) will be documented in this file.
Changes that come from giang17/wine are not listed. They are described in
[PATCHES.md](PATCHES.md).

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/).
A version such as 11.0-1610.1 is the giang17/wine release that the Nix flake
installs, 11.0-1610, and the number of our own version on top of it.

## [11.0-1713.1] - 2026-12-31

### Removed

- The flake no longer includes SDL2. Wine reads game controllers with udev
  instead, so some gamepads may get another button layout.
- The flake no longer changes the header of `rundll32.exe`. giang17/wine declares
  Windows 10 there itself now.

### Fixed

- The services `winebus` and `wineusb`, which give programs access to USB and
  HID devices, didn't start on systems with another PipeWire version than the
  flake. SDL2 couldn't load SDL3 there and ended the process.

## [11.0-1610.2] - 2026-12-26

### Changed

- Wayland: windows that can't be resized tell the compositor so. Tiling
  compositors may open them as floating windows now.

### Fixed

- Wayland: fixed-size windows that change their size right after they open went
  back to an earlier size or were cut off. **Kontakt 8** lost its bottom bar
  this way. In a test with 25 such windows, 3 had the right size before, and now
  all 25 do. Resizable windows that do this can still be cut off in mango.

## [11.0-1610.1] - 2026-12-26

### Fixed

- Wayland: menus, tooltips and drop shadows of plugins made with JUCE 8.0.1 or
  older, such as **Rhodes V8 Pro** and **Superior Drummer 3**, opened as
  separate windows in the middle of the screen. They now open where they belong.

## [11.0-1595.1] - 2026-12-26

The changes to the Wayland driver only matter for programs that run without
Xwayland, for example with `env -u DISPLAY wine program.exe`. Plugins in
yabridge use X11 windows and are not affected. The driver was tested with mango
and sway on an AMD GPU. KWin, Mutter and NVIDIA GPUs were not tested.

### Added

- Wayland: the compositor draws the title bar and the frame of windows if it
  supports xdg-decoration. Before, windows had Wine's own title bar inside the
  compositor's frame. Wine still draws it when the compositor can't or won't,
  and in prefixes where window decorations are turned off (`"Decorated"="N"`,
  which Bottles sets for some bottles).
- Wayland: support for screens with different scales. A window and its menus
  always use the same scale, and a window keeps its size on the screen when it
  moves to another one. With a menu across two screens with scale 1.2 and 1.0, 0
  of 16 clicks arrived before, and now all 16 do.

### Changed

- The flake builds the Wayland driver from this repository. Everything else
  comes from the giang17/wine release.
- Wayland: menus, tooltips and similar windows are popups (`xdg_popup`) instead
  of subsurfaces. Compositors such as mango cut subsurfaces off at the edge of
  the window. When the compositor closes a popup that the program still shows,
  as sway does when the focus changes, it is shown as a subsurface until the
  window has the focus again.

### Fixed

#### Menus

- Clicking an item with a submenu in a JUCE program, such as **EastWest Opus**,
  made the menu jump to the middle of the screen or disappear.
- Menus no longer have black strips where their drop shadows are.
- Small empty windows no longer flash up and take the focus before a menu opens.
- A menu that is moved without being redrawn moves right away.

#### Mouse and keyboard

- Programs ignored all clicks after a window was closed while a mouse button was
  held, for example the About window of **EastWest Opus**. Buttons and keys that
  are held when their window goes away are now released.
- The pointer is no longer kept inside the window while a button is held, so
  sliders can be dragged past the edge.
- Parts of a window that Wine placed outside the screen can be clicked.

#### Window sizes

- New windows no longer grow right after they open on a screen with fractional
  scaling, and rounding no longer resizes them by a pixel.
- A window that leaves fullscreen goes back to its old size. On screens with
  scale 1.0 it kept the size of the screen.

#### Nix flake

- Installers that check for Windows 10 in a .NET custom action, such as **PACE
  License Support 6**, no longer stop with error `0x80070643`. The flake
  declares Windows 10 in the header of `rundll32.exe`.
- The package no longer depends on the compiler that built the Wayland driver,
  which took about 290 MB. This was introduced on 2026-12-25.
- Follow the rename of `unixODBC` to `unixodbc` in nixpkgs.

## [11.0-1428.1] - 2026-12-15

### Added

- A Nix flake that installs the prebuilt giang17/wine release 11.0-1428, with
  the libraries it needs, so it runs on NixOS. `wine`, `wineserver`, `winecfg`
  and the other programs of the release are available as commands.
