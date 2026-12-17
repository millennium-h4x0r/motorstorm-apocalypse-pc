#!/usr/bin/env bash
# Start MotorStorm Apocalypse, setting it up first when it is not built yet.
# This is what a launcher such as Quiver starts; it works the same from a
# terminal or a file manager.
#
# No game code comes with this download. The first start builds the port
# from YOUR copy of the game, on this machine:
#   1. asks where to install it (the build and your saves live there, outside
#      the download, so an update of the download keeps them);
#   2. checks the build tools and offers to install the missing packages;
#   3. asks for your dump and decrypted EBOOT.elf and checks them;
#   4. checks for the PS3 firmware installed in RPCS3;
#   5. runs scripts/setup.sh, scripts/lift.sh and scripts/build.sh there
#      (about 25 minutes on a fast PC; the log is in <install>/work/runs/install-*.log).
# Later starts go straight to the game. A new version of the download is
# copied over the install and built again (saves and settings are kept).
#
#   ./motorstorm-apocalypse.sh            play (set up first if needed)
#   ./motorstorm-apocalypse.sh --setup    run the set-up again
#   ./motorstorm-apocalypse.sh --where    print the install folder
#
# Unattended set-up (tests, scripts): INSTALL_DIR=<dir> GAME_DUMP=<dir with
# PS3_GAME> EBOOT_ELF=<file> ASSUME_YES=1 NO_PLAY=1. Other arguments are
# passed on to the game's own start script.
set -uo pipefail

# ---- this game ---------------------------------------------------------------
GAME_NAME="MotorStorm Apocalypse"
SLUG=motorstorm-apocalypse-pc
TITLE_ID=BCES00484
REGION="BCES-00484 (Europe), version 01.00"
# The decrypted executables the port takes: the disc's own EBOOT.BIN, and the
# same one re-signed for older firmware. They differ in one byte, the SDK
# version in sys_process_param (0x00350001, 0x00340001); the code is the same.
EBOOT_SHA="5a04b01c6c8a52176a827822a8b9f6b857888bf3dc7b0930a31db307672476e1 387c9fb795e1709bd2cf1a1145c0548a0fc911a295aa860a27b41441a15418ff"
PSARC=ms3.psarc                     # the game's one big archive in USRDIR
BIN_REL=work/port/build-vk/MotorStormRecomp
PLAY_REL=work/play.sh
NEED_GB=25                          # free space for the build (the game is linked, not copied)
APT_PKGS="git build-essential cmake ninja-build clang python3 python3-venv pkg-config \
libsdl2-dev libvulkan-dev glslang-dev glslang-tools libpng-dev libfreetype-dev \
zlib1g-dev libavcodec-dev libavformat-dev libavutil-dev libswresample-dev"
NEED_CMDS="git cmake ninja clang++ c++ pkg-config glslangValidator sha256sum"
# Headers checked by compiling an #include: on Arch (CachyOS, Manjaro) the GPU
# driver's vulkan-icd-loader brings vulkan.pc without the headers, so
# pkg-config alone says yes while the build fails.
NEED_HDR="vulkan/vulkan.h"
# zlib is left out of the Arch list: libpng brings it, or CachyOS's zlib-ng-compat.
PAC_PKGS="git base-devel cmake ninja clang python pkgconf sdl2 vulkan-headers \
vulkan-icd-loader glslang spirv-tools libpng freetype2 ffmpeg"
DNF_PKGS="git gcc-c++ make cmake ninja-build clang python3 pkgconf-pkg-config SDL2-devel \
vulkan-headers vulkan-loader-devel glslang glslang-devel spirv-tools libpng-devel \
freetype-devel zlib-devel libavcodec-free-devel libavformat-free-devel \
libavutil-free-devel libswresample-free-devel"
NEED_PC="sdl2 libpng freetype2 zlib libavcodec libavformat libavutil libswresample"
THEME=apocalypse                    # the set-up window's colours, as the game's menu
# ------------------------------------------------------------------------------

PKG="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
SELF="$PKG/$(basename "$(readlink -f "$0")")"
CONF_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/$SLUG"
CONF="$CONF_DIR/install-dir"
VERSION="$(cat "$PKG/VERSION" 2>/dev/null || git -C "$PKG" describe --tags --always 2>/dev/null || echo dev)"
YES="${ASSUME_YES:-}"

say()  { printf '%s\n' "$*"; }
head1(){ printf '\n\033[1m== %s\033[0m\n' "$*"; }
warn() { printf '\033[33m%s\033[0m\n' "$*"; }
die()  {
    printf '\n\033[31m%s\033[0m\n' "$*" >&2
    if [ -z "$YES" ] && [ -t 0 ]; then read -r -p "Press Enter to close. " _; fi
    exit 1
}
ask_yes() {   # <question> -> 0 for yes (Enter = yes)
    [ -n "$YES" ] && return 0
    local a; read -r -p "$1 [Y/n] " a || return 1
    case "$a" in [nN]*) return 1 ;; *) return 0 ;; esac
}
sha_of() { sha256sum "$1" 2>/dev/null | cut -c1-64; }
elf_ok() {   # <file>: one of EBOOT_SHA
    local h; h="$(sha_of "$1")"
    [ -n "$h" ] && case " $EBOOT_SHA " in *" $h "*) true ;; *) false ;; esac
}
pick_dir() {  # <prompt> <default> -> path on stdout (dialog when there is a desktop)
    local p=""
    if [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ] && command -v zenity >/dev/null; then
        p=$(zenity --file-selection --directory --title="$1" --filename="${2:-$HOME}/" 2>/dev/null) || p=""
    fi
    if [ -z "$p" ]; then read -r -e -p "$1: " -i "${2:-}" p || p=""; fi
    p="${p/#\~/$HOME}"; printf '%s' "${p%/}"
}
pick_file() { # <prompt> <start dir>
    local p=""
    if [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ] && command -v zenity >/dev/null; then
        p=$(zenity --file-selection --title="$1" --filename="${2:-$HOME}/" 2>/dev/null) || p=""
    fi
    if [ -z "$p" ]; then read -r -e -p "$1: " p || p=""; fi
    p="${p/#\~/$HOME}"; printf '%s' "$p"
}

# A git checkout builds where it is (the developer's layout, README "Installing").
in_place() { [ -d "$PKG/.git" ]; }
install_dir() {
    if in_place; then echo "$PKG"; elif [ -n "${INSTALL_DIR:-}" ]; then echo "${INSTALL_DIR%/}";
    else cat "$CONF" 2>/dev/null; fi
}
ready() {     # <dir>: built, and from this version of the download
    local d="$1"
    [ -n "$d" ] && [ -x "$d/$BIN_REL" ] || return 1
    in_place && return 0
    [ "$(cat "$d/.installed-version" 2>/dev/null)" = "$VERSION" ]
}

case "${1:-}" in
    --where) install_dir; exit 0 ;;
    --setup) shift; FORCE_SETUP=1 ;;
esac

DIR="$(install_dir)"
if [ -z "${FORCE_SETUP:-}" ] && ready "$DIR"; then
    exec "$DIR/$PLAY_REL" "$@"
fi

# The set-up window (bin/, made from work/setup/setup.cpp: the game's menu
# look, no game code): it asks for what the build needs, checks it, then runs
# this script unattended and shows the build. 10 = built, start the game;
# 3 = no window could be opened, the terminal set-up below takes over.
GUI="$PKG/bin/$SLUG-setup"
if [ -z "$YES" ] && [ -z "${NO_GUI:-}" ] && ! in_place && [ -x "$GUI" ] && [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]; then
    prev=""; [ -n "$DIR" ] && [ -d "$DIR/disc/PS3_GAME" ] && prev="$DIR"
    export GAME_NAME SLUG TITLE_ID REGION EBOOT_SHA PSARC NEED_GB APT_PKGS PAC_PKGS DNF_PKGS NEED_CMDS NEED_PC NEED_HDR VERSION
    SETUP_SCRIPT="$SELF" SETUP_FONTS="$PKG/work/port/assets/fonts" SETUP_THEME="$THEME" SETUP_PREV_DIR="$prev" \
        "$GUI"
    rc=$?
    case "$rc" in
        10) DIR="$(install_dir)"; ready "$DIR" && exec "$DIR/$PLAY_REL" "$@"
            echo "the set-up ended, but $DIR has no build" >&2; exit 1 ;;
        3|126|127) echo "no set-up window could be opened (exit $rc): the set-up runs in a terminal" >&2 ;;
        *) exit "$rc" ;;
    esac
fi

# The terminal set-up: it talks to the player and runs for a long time, so it
# gets a terminal window when started from a launcher or a file manager.
if [ ! -t 0 ] && [ -z "$YES" ] && [ -z "${SETUP_IN_TERMINAL:-}" ]; then
    export SETUP_IN_TERMINAL=1
    args=("$SELF" --setup "$@")
    if command -v gnome-terminal >/dev/null; then exec gnome-terminal --title="$GAME_NAME set-up" -- "${args[@]}"
    elif command -v konsole >/dev/null;      then exec konsole -e "${args[@]}"
    elif command -v xfce4-terminal >/dev/null; then exec xfce4-terminal -x "${args[@]}"
    elif command -v kgx >/dev/null;          then exec kgx -- "${args[@]}"
    elif command -v kitty >/dev/null;        then exec kitty "${args[@]}"
    elif command -v alacritty >/dev/null;    then exec alacritty -e "${args[@]}"
    elif command -v xterm >/dev/null;        then exec xterm -T "$GAME_NAME set-up" -e "${args[@]}"
    fi
    msg="$GAME_NAME has to be set up once, in a terminal. Open one and run: $SELF"
    command -v zenity >/dev/null && zenity --error --text="$msg" 2>/dev/null
    echo "$msg" >&2; exit 1
fi

say "$GAME_NAME for Linux, version $VERSION"
say "No game code comes with this download: the first start builds the port"
say "from your own copy of the game ($REGION). It takes about half an hour."

# ---- 1. where ----------------------------------------------------------------
head1 "1/5 Install folder"
if in_place; then
    say "Building in this checkout: $DIR"
else
    if [ -z "$DIR" ] || [ -n "${FORCE_SETUP:-}" ] && [ -z "${INSTALL_DIR:-}" ]; then
        def="${DIR:-}"
        if [ -z "$def" ]; then
            if [ -d "$HOME/Games" ]; then def="$HOME/Games/$SLUG"; else def="${XDG_DATA_HOME:-$HOME/.local/share}/$SLUG"; fi
        fi
        if [ -n "$YES" ]; then DIR="$def"; else
            say "The build, your saves and settings go here ($NEED_GB GB free needed;"
            say "the game itself is linked, not copied). Updates keep them."
            DIR="$(pick_dir "Install folder" "$def")"
        fi
    fi
    [ -n "$DIR" ] || die "No install folder chosen."
    case "$DIR" in "$PKG"|"$PKG"/*) die "Pick a folder outside the download ($PKG): updates replace it." ;; esac
    mkdir -p "$DIR" || die "Cannot create $DIR"
    DIR="$(cd "$DIR" && pwd)"
    say "Install folder: $DIR"
fi
free_gb=$(df -Pk "$DIR" | awk 'NR==2 {print int($4/1048576)}')
if [ "${free_gb:-0}" -lt "$NEED_GB" ] && [ ! -x "$DIR/$BIN_REL" ]; then
    warn "Only $free_gb GB free there; the build needs about $NEED_GB GB."
    ask_yes "Continue anyway?" || die "Stopped: not enough space."
fi
mem_gb=$(awk '/^MemTotal:/ {print int($2/1048576)}' /proc/meminfo)
[ "${mem_gb:-0}" -lt 15 ] && warn "This machine has $mem_gb GB of memory; 16 GB or more is needed to compile the game's code (the build uses fewer jobs, so it takes longer)."

# The download's files over the install: the port's code changes, while what
# the set-up and the game made there (disc/, the build, saves, settings) stays.
if ! in_place; then
    (cd "$PKG" && tar cf - --exclude=./selected_executable.txt --exclude=./installed-build.txt \
        --exclude=./version.txt --exclude=./LastPlayed.txt --exclude=./quiver-launch.log .) \
        | (cd "$DIR" && tar xf -) || die "Could not copy the port's files to $DIR"
    mkdir -p "$CONF_DIR" && printf '%s\n' "$DIR" > "$CONF"
fi
mkdir -p "$DIR/work/runs"
LOG="$DIR/work/runs/install-$(date +%Y%m%d-%H%M%S).log"

# ---- 2. tools ----------------------------------------------------------------
head1 "2/5 Build tools"
missing() {
    local m="" c
    for c in $NEED_CMDS; do command -v "$c" >/dev/null || m="$m $c"; done
    for c in $NEED_PC; do pkg-config --exists "$c" 2>/dev/null || m="$m $c(dev)"; done
    local cc; cc="$(command -v clang || command -v cc || command -v gcc)"
    if [ -n "$cc" ]; then
        for c in $NEED_HDR; do
            printf '#include <%s>\n' "$c" | "$cc" -E -x c - >/dev/null 2>&1 || m="$m $c"
        done
    fi
    /usr/bin/python3 -c 'import ensurepip, venv' 2>/dev/null || python3 -c 'import ensurepip, venv' 2>/dev/null || m="$m python3-venv"
    printf '%s' "$m"
}
miss="$(missing)"
if [ -n "$miss" ]; then
    warn "Missing:$miss"
    if command -v pacman >/dev/null; then pm="sudo pacman -S --needed"; pkgs="$PAC_PKGS"; distro="Arch, CachyOS or Manjaro"
    elif command -v dnf >/dev/null;  then pm="sudo dnf install";         pkgs="$DNF_PKGS"; distro="Fedora"
    elif command -v apt-get >/dev/null; then pm="sudo apt install";      pkgs="$APT_PKGS"; distro="Ubuntu, Debian or Pop!_OS"
    else pm=""; pkgs="$APT_PKGS"; fi
    if [ -n "$pm" ]; then
        say "On $distro they come with:"
        say "  $pm $pkgs"
        if [ -z "$YES" ] && ask_yes "Install them now (asks for your password)?"; then
            # shellcheck disable=SC2086
            case "$pm" in
                *pacman*) sudo pacman -S --needed --noconfirm $pkgs ;;
                *dnf*)    sudo dnf install -y $pkgs ;;
                *)        sudo apt-get install -y $pkgs ;;
            esac || warn "The package manager did not finish."
        fi
    else
        say "Install these packages (Ubuntu/Debian names, see README.md for others):"
        say "  $APT_PKGS"
    fi
    miss="$(missing)"
    [ -z "$miss" ] || die "Still missing:$miss -- install them and start the game again."
fi
say "All there."

# ---- 3. the game -------------------------------------------------------------
head1 "3/5 Your game"
U="$DIR/disc/PS3_GAME/USRDIR"
game_ok() {
    [ -f "$DIR/disc/PS3_GAME/PARAM.SFO" ] && [ -s "$U/$PSARC" ] && [ -f "$U/EBOOT.elf" ] \
        && elf_ok "$U/EBOOT.elf"
}
if game_ok; then
    say "Game files in place: $DIR/disc"
else
    say "You need your own dump of $GAME_NAME, $REGION:"
    say "the PS3_GAME folder, and its USRDIR/EBOOT.BIN decrypted to EBOOT.elf"
    say "(in RPCS3: Utilities > Decrypt PS3 Binaries, pick EBOOT.BIN)."
    SRC=""
    while :; do
        d="${GAME_DUMP:-}"
        [ -n "$d" ] || d="$(pick_dir "Folder of your dump (the one holding PS3_GAME)" "$HOME")"
        [ -n "$d" ] || die "No game folder chosen."
        if   [ -d "$d/PS3_GAME/USRDIR" ]; then SRC="$d/PS3_GAME"
        elif [ -d "$d/USRDIR" ];          then SRC="$d"
        elif [ "$(basename "$d")" = USRDIR ]; then SRC="$(dirname "$d")"
        else SRC=""; fi
        if [ -n "$SRC" ] && grep -aq "$TITLE_ID" "$SRC/PARAM.SFO" 2>/dev/null; then break; fi
        if [ -n "$SRC" ]; then warn "That is not $TITLE_ID (PARAM.SFO)."; else warn "No PS3_GAME/USRDIR in $d."; fi
        [ -n "${GAME_DUMP:-}" ] && die "GAME_DUMP=$GAME_DUMP is not a $TITLE_ID dump."
    done
    say "Dump: $SRC"
    # The decrypted executable: where RPCS3 or the player usually leaves it.
    ELF=""
    for c in "${EBOOT_ELF:-}" "$SRC/USRDIR/EBOOT.elf" "$SRC/USRDIR/EBOOT.ELF" "$SRC/EBOOT.elf" \
             "$(dirname "$SRC")/EBOOT.elf" "$(dirname "$(dirname "$SRC")")/EBOOT.elf" "$U/EBOOT.elf"; do
        [ -n "$c" ] && [ -f "$c" ] && elf_ok "$c" && { ELF="$c"; break; }
    done
    while [ -z "$ELF" ]; do
        [ -n "${EBOOT_ELF:-}" ] && die "EBOOT_ELF=$EBOOT_ELF is not the $REGION executable."
        say "No decrypted EBOOT.elf of this version found next to the dump."
        c="$(pick_file "Your decrypted EBOOT.elf" "$SRC/USRDIR")"
        [ -n "$c" ] || die "No EBOOT.elf chosen. Decrypt EBOOT.BIN with RPCS3 first."
        if elf_ok "$c"; then ELF="$c"
        else warn "$c is not the decrypted $REGION executable (sha256 $(sha_of "$c")). It must be ${EBOOT_SHA%% *}."; fi
    done
    say "Executable: $ELF (checked)"
    # Link the dump (nothing big is copied), copy the executable.
    mkdir -p "$U" || die "Cannot create $U"
    find "$DIR/disc/PS3_GAME" -maxdepth 2 -type l -delete 2>/dev/null
    for f in "$SRC"/*; do [ "$(basename "$f")" = USRDIR ] || ln -sfn "$f" "$DIR/disc/PS3_GAME/"; done
    for f in "$SRC"/USRDIR/*; do
        case "$(basename "$f")" in EBOOT.*|"$PSARC".*) ;; *) ln -sfn "$f" "$U/" ;; esac
    done
    if [ ! -e "$SRC/USRDIR/$PSARC" ] && ls "$SRC/USRDIR/$PSARC".666* >/dev/null 2>&1; then
        say "Joining the split $PSARC (a dump made for FAT32) into one file in the install folder..."
        rm -f "$U/$PSARC"
        cat "$SRC/USRDIR/$PSARC".666* > "$U/$PSARC" || die "Could not join $PSARC (disk full?)"
    fi
    [ "$ELF" -ef "$U/EBOOT.elf" ] || { rm -f "$U/EBOOT.elf"; cp "$ELF" "$U/EBOOT.elf"; } || die "Could not copy EBOOT.elf"
    game_ok || die "The game files in $DIR/disc are not complete ($PSARC missing?)."
    say "Game files in place: $DIR/disc"
fi

# ---- 4. firmware -------------------------------------------------------------
head1 "4/5 PS3 firmware"
fw=""
find_fw() {
    local c
    for c in "${PS3_DEV_FLASH:-}" "$DIR/dev_flash" "$HOME/.var/app/net.rpcs3.RPCS3/config/rpcs3/dev_flash" \
             "${XDG_CONFIG_HOME:-$HOME/.config}/rpcs3/dev_flash"; do
        [ -n "$c" ] && [ -d "$c/sys/external" ] && { fw="$c"; return 0; }
    done
    return 1
}
until find_fw; do
    warn "The PS3 firmware is not installed. The game needs its system files."
    say "Install RPCS3 (rpcs3.net), then File > Install Firmware and pick PS3UPDAT.PUP"
    say "(the official PS3 system software from playstation.com)."
    [ -n "${FIRMWARE_SKIP:-}" ] && { warn "Going on without the firmware."; break; }
    [ -n "$YES" ] && die "No PS3 firmware found (set PS3_DEV_FLASH to a dev_flash folder)."
    read -r -p "Press Enter to look again, or type skip to go on without it: " a || die "Stopped."
    [ "$a" = skip ] && { warn "Going on without the firmware."; break; }
done
[ -n "$fw" ] && say "Found: $fw"

# ---- 5. build ----------------------------------------------------------------
head1 "5/5 Build (log: $LOG)"
step() {      # <what> <command...>
    say "-- $1"
    shift
    ( cd "$DIR" && "$@" ) 2>&1 | tee -a "$LOG"
    [ "${PIPESTATUS[0]}" -eq 0 ]
}
prev="$(cat "$DIR/.installed-version" 2>/dev/null)"
# A new version may carry a new toolkit patch: start the toolkit from a clean clone.
if ! in_place && [ -n "$prev" ] && [ "$prev" != "$VERSION" ]; then rm -rf "$DIR/ps3recomp"; fi
step "toolkit (ps3recomp, Dear ImGui, Python tools)" scripts/setup.sh \
    || { rm -rf "$DIR/ps3recomp"; step "toolkit, from a fresh clone" scripts/setup.sh; } \
    || die "The toolkit set-up failed (network?). The log: $LOG"
# work/.lifted: written once a translation finished (a stopped one leaves part
# of work/src/recomp behind, which must not be built).
if [ ! -d "$DIR/work/src/recomp" ] || { ! in_place && [ "$(cat "$DIR/work/.lifted" 2>/dev/null)" != "$VERSION" ]; }; then
    rm -f "$DIR/work/.lifted"
    step "translating your executable (a few minutes)" scripts/lift.sh || die "Lifting failed. The log: $LOG"
    printf '%s\n' "$VERSION" > "$DIR/work/.lifted"
fi
step "compiling (the longest part)" scripts/build.sh || die "The build failed. The log: $LOG
Run the game again to carry on where it stopped (with JOBS=2 if it ran out of memory)."
[ -x "$DIR/$BIN_REL" ] || die "The build ended without $BIN_REL. The log: $LOG"
in_place || printf '%s\n' "$VERSION" > "$DIR/.installed-version"

head1 "Done"
say "$GAME_NAME is installed in $DIR."
[ -n "${NO_PLAY:-}" ] && exit 0
say "Starting the game. Connect your controller first."
exec "$DIR/$PLAY_REL" "$@"
