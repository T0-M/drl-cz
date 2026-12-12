# Publishing DRL to the CardputerZero App Store

These steps follow M5Stack's [CardputerZero-AppBuilder](https://github.com/m5stack/CardputerZero-AppBuilder) docs and the store's metadata policy in [CardputerZero/packages](https://github.com/CardputerZero/packages), the same process used for nethack-cz and crawl-cz.

## How the store works

- Every store app is a regular **arm64 `.deb`**. The store app installs it with apt.
- The launcher (APPLaunch) finds apps by their `.desktop` file in `/usr/share/APPLaunch/applications/`. Icons go in `/usr/share/APPLaunch/share/images/` (100×100 PNG).
- Apps must not run as root, and the launcher runs them sandboxed. This app writes only under `~/.local/share/drl-cz`.
- The listing comes from the `store` section of `app-builder.json`. You publish with M5Stack's `czdev` CLI.
- Package names are first come, first served by GitHub login.
- **First release:** a maintainer merges it by hand after you post a short video of the app running on a real device in the PR comments. Later version bumps merge automatically once validation passes.

## What this repo already has

| Requirement | Where | Status |
|---|---|---|
| arm64 `.deb` with a `.desktop` file | `make deb` → `build/drl-cz_1.1.0_arm64.deb` | done |
| No root services, no install-time downloads | none shipped; dependencies are `libc6`, `libncursesw6`, `libtinfo6` | done |
| Real `Maintainer` | `packaging/build-deb.sh` (`MAINTAINER=` to override) | done, set to your GitHub noreply address |
| `store.summary` ≤ 80 chars | 62 chars | done |
| `store.categories` | `Games` | done |
| `store.screenshots`: 1–6 PNGs, 320×170, under `screenshots/` | 6 frames captured from the app | done |
| `store.icon`: square PNG, 128–512 px | `assets/icon-256.png` | done |
| `store.license` (SPDX) | `GPL-2.0-only` (the package ships the DRL binary; the front end itself is MIT) | done |
| `store.share_code`: 4 chars, unique | `DRLC` | check that it's free when you publish |
| Store title unique | `DRL` | check that it's free when you publish |
| `store.permissions` | all false (DRL plays offline) | done |
| `store.locales` | zh-CN, ja | done |
| `store.source_repo` | `https://github.com/T0-M/drl-cz` | done, the repo must be public |

## Naming

The game is called **DRL**. ChaosForge renamed it for trademark reasons, so the app name, the listing and the launcher entry use "DRL" only. Keep it that way in future listings and screenshots. The game's own title screen text is DRL's and is left as it is.

## Licensing checklist (GPL)

Unlike crawl-cz, this package **bundles** a GPL program: DRL is not in Debian, so it's built from source and shipped in the `.deb`. That means:

- The licence and copyright notices are in `/usr/share/doc/drl-cz/` (`copyright`, `LICENSE.drl`, `LICENSE.fpcvalkyrie`). Done.
- The **complete corresponding source** must be available. This repo has the pinned upstream commits, the two patches and the build script, and each release should also carry a source archive (`drl-cz-source.zip`, which includes the exact DRL and FPC Valkyrie trees used). Attach it to the GitHub release when you publish.
- The listing says "unofficial" and "not affiliated with ChaosForge".
- The repo must be **public** before you publish, since it is the source offer and the store's `source_repo`.

## Steps

1. **Test on the device.**
   ```sh
   scp build/drl-cz_1.1.0_arm64.deb pi@<device-ip>:/tmp/
   ssh pi@<device-ip> "sudo apt install -y /tmp/drl-cz_1.1.0_arm64.deb"
   ```
   DRL then shows up in the launcher. Check the arrows, a diagonal (two arrows together), Tab targeting, hold Tab zoom, an inventory screen at Extra large, hold Esc → Save and exit, and *Continue game* afterwards.
2. **Record a short video** of it running on the device for the first-release PR.
3. **Get `czdev`:**
   ```sh
   git clone https://github.com/CardputerZero/CardputerZero-AppBuilder.git
   ~/CardputerZero-AppBuilder/czdev login
   ```
4. **Publish** from this repo's root:
   ```sh
   ~/CardputerZero-AppBuilder/czdev publish --deb build/drl-cz_1.1.0_arm64.deb
   ```
5. **Post the video** as a comment on the PR it opens. After a maintainer merges it, users can find the app by searching or with share code `DRLC`.

## Updating later

Bump `VERSION` (in the `Makefile`) and `version` (in `app-builder.json`), run `make deb`, then `czdev publish --deb build/drl-cz_<new>_arm64.deb`. To move to a newer DRL, change the tags and commits at the top of `packaging/build-drl.sh` and check that the patches still apply (`build-drl.sh` stops if a pinned commit doesn't match).
