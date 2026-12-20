#!/bin/bash
# Which stage makes frames miss the 33.3 ms vblank: turns on
# gta4_native_frame_timeline for a few seconds, reads SurfaceFlinger's
# per-frame times for the game layer, and joins both in frame_timeline.py.
#   frame_timeline.sh [seconds]   (default 4; SurfaceFlinger keeps 128 frames)
set -euo pipefail
. "$(dirname "$0")/env.sh"
SECONDS_TO_RECORD="${1:-4}"
OUT="$(mktemp -d)"
_sf_list="$(adbs shell dumpsys SurfaceFlinger --list | tr -d '\r')"
LAYER=$(printf '%s\n' "$_sf_list" | sed -n "s/^RequestedLayerState{\([^[:space:]]* SurfaceView\[$PKG\/[^[:space:]]*(BLAST)#[0-9]*\).*/\1/p" | head -1)
if [ -z "$LAYER" ]; then
  LAYER=$(printf '%s\n' "$_sf_list" | grep -E "^SurfaceView\[$PKG/.*\(BLAST\)" | head -1)
fi
[ -n "$LAYER" ] || { echo "game surface not found - is the game in the foreground?"; exit 1; }
echo "--gta4_native_frame_timeline=true" | adbs shell "cat > $FILES/live_cvars.txt"
sleep 2
adbs logcat -c
adbs shell "dumpsys SurfaceFlinger --latency-clear '$LAYER'" >/dev/null
: > "$OUT/sf.txt"
for _ in $(seq "$SECONDS_TO_RECORD"); do
  sleep 1
  adbs shell "dumpsys SurfaceFlinger --latency '$LAYER'" | tr -d '\r' >> "$OUT/sf.txt"
done
adbs logcat -d -s LibertyRecomp:W | tr -d '\r' | grep "frame-timeline:" > "$OUT/timeline.txt" || true
echo "--gta4_native_frame_timeline=false" | adbs shell "cat > $FILES/live_cvars.txt"
sleep 2
adbs shell "rm -f $FILES/live_cvars.txt"
python3 "$(dirname "$0")/frame_timeline.py" "$(winpath "$OUT/sf.txt")" "$(winpath "$OUT/timeline.txt")"
rm -rf "$OUT"
