#!/usr/bin/env bash
# Speed bench of the Yu-Gi-Oh! CMC port in Azahar: the installed CIA's
# content, an input script into Free Battle (the user's imported save,
# slot 1, Load Data, Area 1), and the mean vsync/s per screen.
#   tools/ygo_azahar_bench.sh [vsyncs] [extra config lines...]
#     vsyncs   stop there (default 5100: Select Area and Area 1; 10200 also
#              the duel arena, the dialogue and the battle)
#     extra    e.g. vunative=0 or frameskip=1, added to the bench config
# - installs ygo3ds/YGO-CMC-3DS.cia (INSTALL=0 skips; CIA=file: that one)
# - for the run, writes sdmc:/ygocmc_config.txt (threads=2, log=1, prof=1,
#   vsyncs) and sdmc:/ygocmc_input.txt; the card's own config, input
#   script, log and save (ygocmc_save) are moved aside and put back
#   afterwards, also when the run fails or is interrupted
# - Azahar's tick counter is emulated time, so the numbers do not depend
#   on how fast the PC is (the global cpu_clock_percentage must be 100)
# - INPUT=file: another input script in place of the Free Battle one
# - SAVE=dir: the run's save (mc0/BASLUS-20940 in it) in place of a copy
#   of the card's own
# - the run's log is kept as build-ygo/bench/log.txt
# Refuses when Azahar is already running (KILL=1 closes it first).
set -euo pipefail
cd "$(dirname "$0")/.."
vsyncs=${1:-5100}
shift || true
# the Windows user's folder; set WINHOME to override
WINHOME=${WINHOME:-$(wslpath "$(/mnt/c/Windows/System32/cmd.exe /c 'echo %USERPROFILE%' 2>/dev/null | tr -d '\r')")}
AZ=$WINHOME/AppData/Roaming/Azahar
EXE=$WINHOME/Downloads/azahar-windows-mxe-2127.0.1
SD=$AZ/sdmc
TID=0004000009AE9A00
CONTENT_DIR="$SD/Nintendo 3DS/00000000000000000000000000000000/00000000000000000000000000000000/title/00040000/09ae9a00/content"
ASIDE=$SD/ygocmc_bench_aside
OUT=build-ygo/bench
tasklist=/mnt/c/Windows/System32/tasklist.exe
taskkill=/mnt/c/Windows/System32/taskkill.exe

running() { "$tasklist" /FI "IMAGENAME eq azahar.exe" /FO CSV /NH | grep -qi azahar; }
close_azahar() { if running; then "$taskkill" /IM azahar.exe /F >/dev/null 2>&1 || true; sleep 3; fi; }
clear_shaders() {
    rm -f "$AZ"/shaders/opengl/transferable/$TID.bin* \
          "$AZ"/shaders/opengl/precompiled/separable/$TID.bin* 2>/dev/null || true
}

tr -d '\r' < "$AZ/config/qt-config.ini" | grep -qx 'cpu_clock_percentage=100' \
    || { echo "Azahar's global cpu_clock_percentage is not 100" >&2; exit 2; }
if running; then
    [ "${KILL:-}" = 1 ] || { echo "Azahar is running: close it first (or KILL=1)" >&2; exit 3; }
    close_azahar
fi
[ ! -e "$ASIDE" ] || { echo "a bench was interrupted: $ASIDE holds the card's own files; move them back first" >&2; exit 2; }
[ -d "$SD/ygocmc_save" ] || { echo "no $SD/ygocmc_save (the imported save)" >&2; exit 2; }

if [ "${INSTALL:-1}" = 1 ]; then
    cp "${CIA:-ygo3ds/YGO-CMC-3DS.cia}" "$AZ/YGO-CMC-3DS.cia"
    (cd "$EXE" && ./azahar.exe -i "$(wslpath -w "$AZ/YGO-CMC-3DS.cia")" >/dev/null 2>&1) || true
    close_azahar
fi
app=$(ls "$CONTENT_DIR"/*.app | head -1)
[ -f "$app" ] || { echo "the title is not installed" >&2; exit 2; }

# the card's own files aside; put back on any exit
mkdir "$ASIDE"
restore() {
    close_azahar
    clear_shaders
    if [ -f "$SD/ygocmc_log.txt" ]; then mkdir -p "$OUT"; cp "$SD/ygocmc_log.txt" "$OUT/log.txt"; fi
    rm -f "$SD/ygocmc_config.txt" "$SD/ygocmc_input.txt" "$SD/ygocmc_log.txt"
    # the run's copy of the save goes only when the original is aside
    if [ -d "$ASIDE/ygocmc_save" ]; then rm -rf "$SD/ygocmc_save"; fi
    for f in ygocmc_save ygocmc_config.txt ygocmc_input.txt ygocmc_log.txt; do
        [ ! -e "$ASIDE/$f" ] || mv "$ASIDE/$f" "$SD/$f"
    done
    rmdir "$ASIDE"
}
trap restore EXIT
trap 'exit 143' TERM INT HUP     # (a timeout: bash alone would skip EXIT)
for f in ygocmc_config.txt ygocmc_input.txt ygocmc_log.txt; do
    [ ! -e "$SD/$f" ] || mv "$SD/$f" "$ASIDE/$f"
done
mv "$SD/ygocmc_save" "$ASIDE/ygocmc_save"
cp -r "${SAVE:-$ASIDE/ygocmc_save}" "$SD/ygocmc_save"

{ echo threads=2; echo log=1; echo "prof=${PROF:-1}"; echo "vsyncs=$vsyncs"; echo pace=0; for l in "$@"; do echo "$l"; done; } \
    > "$SD/ygocmc_config.txt"
if [ -n "${INPUT:-}" ]; then
    cp "$INPUT" "$SD/ygocmc_input.txt"
else
    cp platform/pc-ygo/scripts/freebattle_psv.txt "$SD/ygocmc_input.txt"
    # the duel: CROSS through the dialogue and the order cards (to ~9400), then
    # capsules are summoned: the battle itself
    for ((v = 7000; v < 16000; v += 100)); do echo "$v 4000"; echo "$((v + 10)) 0"; done \
        >> "$SD/ygocmc_input.txt"
fi

clear_shaders
t0=$(date +%s)
win_app=$(wslpath -w "$app")
(cd "$EXE" && ./azahar.exe "$win_app" >/dev/null 2>&1 &)
until grep -q '^ps2rt stopped' "$SD/ygocmc_log.txt" 2>/dev/null; do
    sleep 5
    [ $(( $(date +%s) - t0 )) -lt 1500 ] || { echo "no end after 25 minutes" >&2; break; }
    running || { echo "Azahar closed early" >&2; break; }
done
echo "wall time $(( $(date +%s) - t0 )) s"
close_azahar
mkdir -p "$OUT"
cp "$SD/ygocmc_log.txt" "$OUT/log.txt"

# the speed lines, placed by the sum of their vsyncs, averaged per screen
# (vsyncs in the window / emulated seconds in it)
awk '
/^speed last s:/ {
    match($0, /: [0-9.]+ s wall/); w = substr($0, RSTART + 2, RLENGTH - 9) + 0
    match($0, /vsyncs [0-9]+/); n = substr($0, RSTART + 7, RLENGTH - 7) + 0
    at += n
    for (i = 1; i <= k; i++) if (at > lo[i] && at <= hi[i]) { V[i] += n; W[i] += w }
}
BEGIN {
    k = 0
    lo[++k] = 1600; hi[k] = 2600; nm[k] = "menus (1600-2600)"
    lo[++k] = 4250; hi[k] = 4400; nm[k] = "Select Area (4250-4400)"
    lo[++k] = 4450; hi[k] = 5100; nm[k] = "Area 1 (4450-5100)"
    lo[++k] = 6300; hi[k] = 7000; nm[k] = "duel arena (6300-7000)"
    lo[++k] = 6500; hi[k] = 7400; nm[k] = "dialogue (6500-7400)"
    lo[++k] = 7640; hi[k] = 8040; nm[k] = "zoom (7640-8040)"
    lo[++k] = 9550; hi[k] = 10150; nm[k] = "battle (9550-10150)"
}
END {
    printf "reached vsync %d\n", at
    for (i = 1; i <= k; i++) if (W[i] > 0) printf "%-28s %6.2f vsync/s (%d vsyncs, %.1f s)\n", nm[i], V[i] / W[i], V[i], W[i]
}' "$OUT/log.txt" | tee "$OUT/result.txt"
