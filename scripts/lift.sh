#!/usr/bin/env bash
# Lift the game's code from YOUR decrypted executable into work/: the PPU
# into work/src/recomp, the SPU images into work/port/spu. Nothing produced
# here may be shared: it is the game's code, translated.
#
#   scripts/lift.sh [path/to/EBOOT.elf]   (default: disc/PS3_GAME/USRDIR/EBOOT.elf)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DIR="${PS3RECOMP_DIR:-$ROOT/ps3recomp}"
PY="${PYTHON:-$ROOT/.venv/bin/python}"
ELF="${1:-$ROOT/disc/PS3_GAME/USRDIR/EBOOT.elf}"
# The addresses in this port are those of BCES-00484 (Europe) version 01.00.
# Two decrypted files of it exist, the same but for the SDK version in
# sys_process_param: the disc's EBOOT.BIN, and one re-signed for older firmware.
EXPECT="5a04b01c6c8a52176a827822a8b9f6b857888bf3dc7b0930a31db307672476e1 387c9fb795e1709bd2cf1a1145c0548a0fc911a295aa860a27b41441a15418ff"

[ -f "$ELF" ] || { echo "no decrypted executable at $ELF (see README: Dump and decrypt)" >&2; exit 1; }
[ -d "$DIR/tools" ] || { echo "no toolkit at $DIR -- run scripts/setup.sh" >&2; exit 1; }
got=$(sha256sum "$ELF" | cut -c1-64)
if [[ " $EXPECT " != *" $got "* ]]; then
    echo "warning: $ELF is not the BCES-00484 01.00 executable this port was made for" >&2
    echo "         (sha256 $got); the lift may build but the port will not run it" >&2
fi

name=$(basename "$ELF"); name="${name%.*}"
# The PPU codegen (docs/NOTES.md, "PPU codegen performance"): FPRs/VRs in
# locals, the lean memory paths (needs runtime/spu/spu_coherency.c's byte map),
# r1-relative fast path, XER split, single-NaN-test FP, byte-keyed chunks.
# PPU_LIFT_LEGACY=1 lifts as before (GPR locals only, line-keyed chunks).
if [ -n "${PPU_LIFT_LEGACY:-}" ]; then
    PPU_FLAGS="--local-regs"
else
    PPU_FLAGS="--local-regs --local-fprs --local-vrs --fast-mm --coh-bytemap --stack-fast --lean-fp --split-xer --chunks 140"
fi
# The PPU lift on several processes (ppu_lifter.py --jobs: the same output,
# byte for byte, as one process): up to 16, no more than the CPU threads or
# 1.5 GB of the free memory each. PORT_LIFT_JOBS=<n> overrides (1: serial).
if [ -z "${PORT_LIFT_JOBS:-}" ]; then
    avail_mb=$(awk '/^MemAvailable:/ {print int($2 / 1024)}' /proc/meminfo 2>/dev/null || echo 0)
    PORT_LIFT_JOBS=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 1)
    [ "$PORT_LIFT_JOBS" -gt 16 ] && PORT_LIFT_JOBS=16
    if [ "${avail_mb:-0}" -gt 0 ] && [ $(( avail_mb / 1536 )) -lt "$PORT_LIFT_JOBS" ]; then PORT_LIFT_JOBS=$(( avail_mb / 1536 )); fi
    [ "$PORT_LIFT_JOBS" -lt 1 ] && PORT_LIFT_JOBS=1
fi
rm -rf "$ROOT/work/src/recomp"
mkdir -p "$ROOT/work/out" "$ROOT/work/src"
"$PY" "$DIR/tools/ppu_loader.py" "$ELF" -o "$ROOT/work/out"
"$PY" "$DIR/tools/ppu_lifter.py" "$ELF" \
    --functions "$ROOT/work/out/$name.functions.json" \
    --hle-stubs "$ROOT/work/out/$name.imports.json" \
    --code-end 0x13d0468 $PPU_FLAGS --jobs "$PORT_LIFT_JOBS" --output "$ROOT/work/src/recomp"
# Native stand-ins for some lifted functions and loops (work/port/ppu_native.cpp).
"$PY" "$ROOT/work/tools/ppu_native_entries.py" --recomp "$ROOT/work/src/recomp"
"$PY" "$ROOT/work/tools/lift_spu.py" --toolkit "$DIR" --eboot "$ELF" --spu-dir "$ROOT/work/port/spu"
echo "lifted: work/src/recomp (PPU), work/port/spu (SPU)"
