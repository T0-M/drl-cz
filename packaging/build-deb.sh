#!/usr/bin/env bash
# Build build/drl-cz_<version>_arm64.deb from build/drl-cz (the front end)
# and build/drl (the game, staged by packaging/build-drl.sh).
set -euo pipefail
cd "$(dirname "$0")/.."

PKG=drl-cz
VERSION="${VERSION:-$(python3 -c 'import json;print(json.load(open("app-builder.json"))["version"])')}"
ARCH="${ARCH:-arm64}"
MAINTAINER="${MAINTAINER:-T0-M <86281581+T0-M@users.noreply.github.com>}"
STAGE=build/deb
OUT="build/${PKG}_${VERSION}_${ARCH}.deb"

[[ -x build/drl-cz ]] || { echo "build/drl-cz missing: run make first" >&2; exit 1; }
[[ -x build/drl/lib/drl ]] || { echo "build/drl missing: run make drl first" >&2; exit 1; }

rm -rf "$STAGE"
install -D -m 0755 build/drl-cz                   "$STAGE/usr/bin/drl-cz"
install -D -m 0755 build/drl/lib/drl              "$STAGE/usr/lib/drl-cz/drl"
mkdir -p "$STAGE/usr/share/drl-cz"
cp -r build/drl/share/. "$STAGE/usr/share/drl-cz/"
find "$STAGE/usr/share/drl-cz" -type d -exec chmod 0755 {} +
find "$STAGE/usr/share/drl-cz" -type f -exec chmod 0644 {} +
install -D -m 0644 packaging/drl-cz.desktop       "$STAGE/usr/share/APPLaunch/applications/drl-cz.desktop"
install -D -m 0644 assets/drl-cz.png              "$STAGE/usr/share/APPLaunch/share/images/drl-cz.png"
install -D -m 0644 README.md                      "$STAGE/usr/share/doc/$PKG/README.md"
install -D -m 0644 packaging/copyright            "$STAGE/usr/share/doc/$PKG/copyright"
install -D -m 0644 build/drl/LICENSE.drl          "$STAGE/usr/share/doc/$PKG/LICENSE.drl"
install -D -m 0644 build/drl/LICENSE.fpcvalkyrie  "$STAGE/usr/share/doc/$PKG/LICENSE.fpcvalkyrie"
strip --strip-unneeded "$STAGE/usr/bin/drl-cz" 2>/dev/null || true

SIZE=$(du -sk "$STAGE" | cut -f1)
mkdir -p "$STAGE/DEBIAN"
cat > "$STAGE/DEBIAN/control" <<CTRL
Package: $PKG
Version: $VERSION
Architecture: $ARCH
Maintainer: $MAINTAINER
Installed-Size: $SIZE
Depends: libc6 (>= 2.34), libncursesw6 (>= 6), libtinfo6 (>= 6)
Section: games
Priority: optional
Homepage: https://github.com/T0-M/drl-cz
Description: DRL, the open-source roguelike, for the M5Stack CardputerZero
 Unofficial port of DRL by Kornel Kisielewicz and ChaosForge to the
 CardputerZero's 320x170 display and keyboard. It runs
 DRL's console version in an 80x25 terminal. A Fit view shows the whole
 screen; Medium, Large and Extra large views enlarge the map around the
 player, with the messages above and the status below. Two arrow keys
 pressed together move diagonally. Saves stay in the user's home folder.
 Not affiliated with ChaosForge.
CTRL

dpkg-deb --root-owner-group --build "$STAGE" "$OUT"
echo "built $OUT"
