<p align="center"><img src="docs/img/icon-128.png" width="96" alt="DRL for CardputerZero icon"></p>

# DRL for CardputerZero

An unofficial port of **DRL**, ChaosForge's open-source sci-fi roguelike by Kornel Kisielewicz, to the M5Stack CardputerZero (320×170 screen, 46-key keyboard).

It builds DRL 0.10.9 from [ChaosForge's source](https://github.com/ChaosForge/doomrl), runs its console version in a real **80×25** terminal, and draws that straight to the framebuffer. Everything plays offline.

| View | Map | Around it |
|---|---|---|
| Fit | 4×6 px, the whole 80×25 screen | everything as DRL draws it |
| Medium | 5×8 px, 64×17 squares centred on you | 2 message lines above, status below, in 4×6 text |
| Large | 6×10 px, 53×13 squares | messages and status in 5×8 text |
| Extra large | 8×13 px, 40×10 squares | messages in 6×10 text, status in 5×8 |

**Hold Tab** (about half a second) to cycle through the views. A quick tap of Tab is still DRL's "next target", and Fn+Tab also zooms. Full-screen menus and pop-ups, such as the inventory, traits, help and DRL's Esc menu, are shown on their own in the current zoom font: frames are dropped, side-by-side panels are stacked and long lines are word-wrapped. If a screen is still too tall it follows DRL's highlighted choice, and **Fn+K / Fn+L** scroll it.

DRL's welcome text, the credits and the story text between levels are always shown in a large reading view, at least the Large font even in Fit. DRL's lines are joined into paragraphs again and re-wrapped to the screen, and **the arrows scroll** them (left/right or Fn+K / Fn+L by a page). Story text follows the typing until you scroll. Enter and Esc still go to DRL.

## Screenshots

Real frames from the app at the device's 320×170 resolution, shown at 2×.

| Menu | Fit (whole 80×25 screen) |
|---|---|
| <img src="docs/img/menu@2x.png" width="400" alt="Main menu"> | <img src="docs/img/fit@2x.png" width="400" alt="Fit view"> |
| **Medium** | **Large** |
| <img src="docs/img/medium@2x.png" width="400" alt="Medium view"> | <img src="docs/img/large@2x.png" width="400" alt="Large view"> |
| **Extra large** | **Inventory, Medium** |
| <img src="docs/img/xl@2x.png" width="400" alt="Extra large view"> | <img src="docs/img/inventory@2x.png" width="400" alt="Inventory at Medium zoom"> |

## Keys

| Key | Does |
|---|---|
| Fn + F / Z / X / C | arrows ↑ ← ↓ →: move |
| Two arrows together (e.g. Fn+F+Z) | move diagonally |
| Fn + N / K / M / L | diagonals ↖ ↗ ↙ ↘ (DRL's Home / PgUp / End / PgDn) |
| Shift + arrow | run (sent as DRL's run key `,` and the direction) |
| `f` / `t` / Tab (tap) | fire / choose a target / next target |
| `r`, `z`, `g`, `Space` | reload, swap weapons, pick up, use doors and stairs |
| `i` / `e` / `y` / `p` | inventory, equipment, traits, player |
| `s` / `l` / `h` | message log, look around, DRL's help |
| Hold Tab, or Fn + Tab | zoom: Fit / Medium / Large / Extra large |
| Esc (tap) | DRL's menu, cancel, close screens |
| Hold Esc (1.2 s) | pause menu: resume, zoom, keys & help, save and exit |
| Sym + key | the symbols printed on the keys |

A tap of Esc is sent to DRL when you let go, so holding it opens only the pause menu. A lone arrow is held back for 70 ms in case its partner arrives for a diagonal.

**Keys & help** (on the app's menu, and in the pause menu while playing) lists the app's keys and DRL's main commands. F / X scroll it, Fn+K / L or Space page through it, and Esc or Enter goes back.

To see what your keyboard sends, start the app with `CZ_KEYLOG=/tmp/keys.txt drl-cz`.

The launcher shows the app as **DRL**.

## Saving

**Save and exit** in the pause menu opens DRL's own menu, picks *Save & Quit*, then *Exit* on DRL's main menu, and brings you back to the app's menu. You can also save from DRL's Esc menu yourself. **Play DRL** then offers *Continue game*.

DRL keeps everything relative to its working folder, so each user gets `~/.local/share/drl-cz/` with links to the game data and their own `config.lua`, `settings.lua`, saves, high scores, mortems and logs. Nothing is written outside the home folder, which matters because the launcher starts apps sandboxed. `config.lua` defaults to console graphics and no sound. Delete it to get the defaults back after an update.

Mods: drop a module `.wad` into `~/.local/share/drl-cz/modules/`.

## Installing

Install DRL from the CardputerZero App Store. To install the `.deb` yourself use apt, so that it checks the (already installed) dependencies:

```sh
sudo apt install ./drl-cz_1.1.1_arm64.deb
```

It needs only `libc6` (2.34 or newer) and ncurses (`libncursesw6`, `libtinfo6`), which every Debian 12 and 13 system has. Nothing is downloaded at install time.

## Build

On the device, or on any arm64 Debian or Ubuntu machine:

```sh
sudo apt install build-essential git fpc lua5.1 liblua5.1-0-dev libncurses-dev dpkg-dev python3
make                 # -> build/drl-cz (the front end)
make drl             # -> build/drl (fetches, patches and builds DRL)
make deb             # -> build/drl-cz_<version>_arm64.deb
```

`make drl` runs `packaging/build-drl.sh`. It clones DRL (tag `0_10_9a`) and the FPC Valkyrie engine (tag `0_10_9`) at pinned commits, applies the patches in `patches/` and builds with Free Pascal. The release `.deb` was built in an Ubuntu 22.04 arm64 root (glibc 2.35) so that it runs on Debian 12 and 13.

For testing without a device, `CZ_HEADLESS=1` skips the framebuffer and `CZ_SCRIPT` drives the app, for example `CZ_SCRIPT="key enter; wait 5000; key zoom; snap /tmp/a.ppm; quit"`. `chord up left` presses two arrows together, `dump FILE` writes the terminal text. `CZ_DRL` and `CZ_DRL_SHARE` point at another DRL binary and data folder, and `CZ_AUTOSTART=1` starts the game straight away.

## Licensing

- **DRL** (the game binary in `/usr/lib/drl-cz` and its data in `/usr/share/drl-cz`) is © 2002–2026 Kornel Kisielewicz, ChaosForge and contributors, under the **GNU GPL version 2**. This package builds it unmodified from ChaosForge's source, except for the two engine patches in `patches/`. The exact commits, the patches and the build script are in this repository, which is the corresponding source. A complete source archive is published with each release.
- **FPC Valkyrie** (the engine, linked into the game) is MIT, **Lua 5.1** (linked in) is MIT, and the Free Pascal run-time library is LGPL with a static-linking exception.
- **This front end** (everything else in this repository) is MIT. It includes [libvterm](https://www.leonerd.org.uk/code/libvterm/) (MIT) and glyphs from the X11 misc-fixed fonts (public domain). See `LICENSE` and `packaging/copyright`.
- This is an unofficial port. It is not affiliated with or endorsed by ChaosForge. If you enjoy it, consider supporting ChaosForge by buying *Jupiter Hell Classic*, the commercial expansion of DRL.
