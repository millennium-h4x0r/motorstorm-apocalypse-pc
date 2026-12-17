#!/usr/bin/env bash
# Make the release download, dist/motorstorm-apocalypse-pc-linux-x86_64.tar.gz:
# the committed files of HEAD (or <ref>), a VERSION file, and bin/, the set-up
# window built from work/setup/setup.cpp (SDL2 and Dear ImGui; no game code).
# Only what git tracks goes in besides those, so nothing of the game can
# (scripts/check_clean.sh guards what git tracks). The download builds the
# game from the player's own copy on its first start (motorstorm-apocalypse.sh).
#
#   scripts/package.sh [<ref>] [<version>]     default: HEAD, git describe
# Needs the toolkit's Dear ImGui (scripts/setup.sh) and libsdl2-dev, libpng-dev.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SLUG=motorstorm-apocalypse-pc
REF="${1:-HEAD}"
VERSION="${2:-$(git -C "$ROOT" describe --tags --always "$REF")}"
IMGUI="${IMGUI_DIR:-${PS3RECOMP_DIR:-$ROOT/ps3recomp}/libs/thirdparty/imgui}"
OUT="$ROOT/dist/$SLUG-linux-x86_64.tar.gz"
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
STAGE="$TMP/$SLUG"
mkdir -p "$STAGE/bin" "$ROOT/dist"
git -C "$ROOT" archive --format=tar "$REF" | tar -x -C "$STAGE"
printf '%s\n' "$VERSION" > "$STAGE/VERSION"
[ -f "$IMGUI/imgui.cpp" ] || { echo "no Dear ImGui at $IMGUI -- run scripts/setup.sh" >&2; exit 1; }
# shellcheck disable=SC2046
c++ -std=c++17 -O2 -s -ffile-prefix-map="$IMGUI"=imgui -ffile-prefix-map="$STAGE"=. -I"$IMGUI" -I"$IMGUI/backends" "$STAGE/work/setup/setup.cpp" \
    "$IMGUI/imgui.cpp" "$IMGUI/imgui_draw.cpp" "$IMGUI/imgui_tables.cpp" "$IMGUI/imgui_widgets.cpp" \
    "$IMGUI/backends/imgui_impl_sdl2.cpp" "$IMGUI/backends/imgui_impl_sdlrenderer2.cpp" \
    $(pkg-config --cflags --libs sdl2 libpng) -lpthread -o "$STAGE/bin/$SLUG-setup"
# Nothing of the machine it was made on: the compiler writes source paths into
# the program (assert's __FILE__), and those name the home folder.
if command grep -raFl -e "$HOME" -e "$ROOT" "$STAGE"; then echo "the files above hold a path of this machine" >&2; exit 1; fi
tar -C "$TMP" --owner=0 --group=0 --numeric-owner -czf "$OUT" "$SLUG"
(cd "$ROOT/dist" && sha256sum "$(basename "$OUT")" > SHA256SUMS)
echo "$OUT ($VERSION, $(du -h "$OUT" | cut -f1))"
