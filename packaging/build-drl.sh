#!/usr/bin/env bash
# Fetch DRL and the FPC Valkyrie engine at pinned upstream commits, build the
# console game with Free Pascal, and stage it in build/drl/:
#   build/drl/lib/drl            the game binary  -> /usr/lib/drl-cz/drl
#   build/drl/share/...          its data          -> /usr/share/drl-cz/
# Needs: git fpc lua5.1 liblua5.1-0-dev libncurses-dev (arm64 to build for the device).
set -euo pipefail
cd "$(dirname "$0")/.."

DRL_REPO=https://github.com/ChaosForge/doomrl
DRL_TAG=0_10_9a
DRL_COMMIT=91f7c637c4229c4783790484092a8a5e7bb11ab7
FPCV_REPO=https://github.com/ChaosForge/fpcvalkyrie
FPCV_TAG=0_10_9
FPCV_COMMIT=d0aa3a4fc1fd0fbc3c15e72c9889d4341a373716

UP=build/upstream
OUT=build/drl

fetch() { # dir repo tag commit
    local dir=$1 repo=$2 tag=$3 commit=$4
    if [[ ! -d $dir/.git ]]; then
        rm -rf "$dir"
        git -c advice.detachedHead=false clone -q --depth 1 --branch "$tag" "$repo" "$dir"
    fi
    local have
    have=$(git -C "$dir" rev-parse HEAD)
    [[ $have == "$commit" ]] || { echo "$dir: expected $commit, got $have" >&2; exit 1; }
}

mkdir -p "$UP"
fetch "$UP/drl" "$DRL_REPO" "$DRL_TAG" "$DRL_COMMIT"
fetch "$UP/fpcvalkyrie" "$FPCV_REPO" "$FPCV_TAG" "$FPCV_COMMIT"

# Patches (see patches/README.md)
for p in patches/fpcvalkyrie-*.patch; do
    git -C "$UP/fpcvalkyrie" apply --check "$PWD/$p" 2>/dev/null && git -C "$UP/fpcvalkyrie" apply "$PWD/$p"
done

VALK=$(cd "$UP/fpcvalkyrie" && pwd)/
printf 'VALKYRIE_ROOT = "%s"\nOS = "LINUX"\n' "$VALK" > "$UP/drl/config.lua"
mkdir -p "$UP/drl/tmp"
( cd "$UP/drl" && lua5.1 makefile.lua )
[[ -x $UP/drl/bin/drl ]] || { echo "DRL build failed" >&2; exit 1; }

B=$UP/drl/bin
rm -rf "$OUT"
install -D -m 0755 "$B/drl" "$OUT/lib/drl"
strip --strip-unneeded "$OUT/lib/drl" 2>/dev/null || true
S=$OUT/share
mkdir -p "$S/data" "$S/modules"
cp -r "$B/data/core" "$B/data/drl" "$S/data/"
rm -rf "$S/data/drl/graphics"          # tiles art: the console version doesn't use it
cp -r "$B/modules/classic.module" "$S/modules/"
install -m 0644 "$B/font.dat" "$B/manual.txt" "$B/version.txt" "$B/version_api.txt" "$S/"
# Console graphics and no sound by default; players can edit their own copy.
sed -e 's/^Graphics = "TILES"/Graphics = "CONSOLE"/' \
    -e 's/^SoundEngine = "DEFAULT"/SoundEngine = "NONE"/' "$B/config.lua" > "$S/config.lua"
grep -q '^Graphics = "CONSOLE"' "$S/config.lua" && grep -q '^SoundEngine = "NONE"' "$S/config.lua" \
    || { echo "config.lua defaults not patched" >&2; exit 1; }
install -m 0644 "$UP/drl/LICENSE" "$OUT/LICENSE.drl"
install -m 0644 "$UP/fpcvalkyrie/LICENSE" "$OUT/LICENSE.fpcvalkyrie"
echo "staged DRL $DRL_TAG in $OUT"
