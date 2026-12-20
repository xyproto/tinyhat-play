# Homebrew Search

A C+GTK frontend for searching for, downloading and playing a homebrew retro game.

It searches the CHIP-8 Archive (for CHIP-8), DuckDuckGo and itch.io, downloads the game to `~/roms/$PLATFORM` (or `~/DOS`) and starts it.

When the system is offline, it does not search, but says so and lists the games that have already been downloaded, to pick one to play (with `fuzzel` on Tiny Hat).

Included programs:

* `tinyhat-play`, the GTK4 search and download window. `tinyhat-play --choose TITLE` shows a searchable list of the lines on stdin and prints the chosen one, which `tinyhat-emulate` uses for picking games.
* `tinyhat-games`, the Game Library: a GTK4 launcher for installed games and a catalog (`/usr/share/tinyhat/games.tsv`) of free games, with Windows games installed into sandboxed Wine folders.
* `tinyhat-getgame`, which installs, starts and uninstalls catalog games: `tinyhat-getgame --install|--run|--uninstall TITLE`.
* `tinyhat-emulate`, which starts a game for one of the supported platforms, or lets you pick one from `~/roms/PLATFORM` and USB sticks: `tinyhat-emulate nes|snes|genesis|sms|gba|c64|zx [game]`.
* `tinyhat-retro`, a small SDL3 libretro frontend, used for the NES, Genesis, Master System and ZX Spectrum cores, with gamepad support.
  Keyboard: the arrow keys, `S` or Space for B, `D` for A, `A` for Y, `W` for X, `Q` and `E` for L and R, Enter for Start and Right Shift for Select.
  Player 2 uses the numpad: `8` `4` `5` `6` to move, `0` for B, `.` for A, `1` for Y, `3` for X, `7` and `9` for L and R, Enter for Start and `+` for Select. The numpad works with Num Lock on or off.
  Genesis: `A` `S` `D` for A, B and C, `Q` `W` `E` for X, Y and Z and Right Shift for Mode. Master System: `S` and `D` for 1 and 2.

## Building

    make
    make install PREFIX=/usr DESTDIR="$pkgdir"

Build dependencies: `gtk4`, `curl` and `sdl3`. The Game Library also uses `bubblewrap` at runtime.

## Supported emulators

| Platform | Program |
| --- | --- |
| SNES | `zsnes` |
| Game Boy Advance | `mgba` (the SDL frontend) |
| NES | `libretro-nestopia` |
| Sega Genesis and Master System | `libretro-blastem` |
| C64 | `vice` (`x64sc`, `x128` and `xvic`) |
| DOS | `dosbox-x` (or `tinyhat-dosbox` on Tiny Hat) |
| TIC-80 | `tic-80` |
| CHIP-8 | `octo-run` (from [c-octo](https://github.com/JohnEarnest/c-octo)) |
| ZX Spectrum | `libretro-fuse` |
| Windows (WINE) | `wine` (the platform is only shown when `wine` is in the `PATH`) |

On [Tiny Hat](https://roboticoverlords.org/tinyhat), `fuzzel`, `tinyhat-pick` and `tinyhat-notice` are used when available.

### General info

* License: BSD-3
* Version: 1.3.13
