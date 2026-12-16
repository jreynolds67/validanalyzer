#!/bin/sh
# Generator -> file -> `valid analyze` round trip (ctest: generator_roundtrip).
#
# Two renders with different deliberate offsets must read back with that
# difference to 0.1 ms on every channel. Differential, so the decoder's own
# constant bias cancels (spec 8.2). Channel 5 carries an extra +20 ms in the
# second render. Exit 77 (skip) without ffmpeg.
#
#   generator_roundtrip.sh <valid> <repo root> <work dir>
set -eu
VALID=$1; ROOT=$2; WORK=$3
command -v ffmpeg >/dev/null 2>&1 || exit 77
mkdir -p "$WORK"
cd "$ROOT"
"$VALID" generate --quiet --format 720p59.94 --cycles 6 --offset-ms -7.3 "$WORK/a.mov" >/dev/null
"$VALID" generate --quiet --format 720p59.94 --cycles 6 --offset-ms 12.5 \
    --channel-offset 5=20 "$WORK/b.mov" >/dev/null
"$VALID" analyze "$WORK/a.mov" > "$WORK/a.txt"
"$VALID" analyze "$WORK/b.mov" > "$WORK/b.txt"
awk '
  ($2 == "left" || $2 == "right") && FNR == NR { a[$1] = $4; sa[$1] = $9; next }
  ($2 == "left" || $2 == "right") {
    want = ($1 == 5) ? 39.8 : 19.8
    d = $4 - a[$1]; e = d - want; if (e < 0) e = -e; n++
    printf "ch %2d  delta %+.4f ms  want %+.1f  error %.4f  %s/%s\n", $1, d, want, e, sa[$1], $9
    if (e > 0.1 || $9 != "LOCKED" || sa[$1] != "LOCKED") bad++
  }
  END { if (n != 16) print "expected 16 channels, got " n; exit (n == 16 && !bad) ? 0 : 1 }
' "$WORK/a.txt" "$WORK/b.txt"

# BLITS on channels 1-6 is timed on its 12 s sequence (one reading per
# sequence, LOCKED from the second), a muted channel reads NO_TONE, and the
# VALID channels still lock.
"$VALID" generate --quiet --format 720p59.94 --cycles 12 --tones blits --mute 16 \
    "$WORK/c.mov" >/dev/null 2>&1
"$VALID" analyze "$WORK/c.mov" > "$WORK/c.txt"
awk '
  $1 ~ /^[0-9]+$/ && ($2 == "left" || $2 == "right" || $2 == "none") {
    want = ($1 == 16) ? "NO_TONE" : "LOCKED"
    printf "ch %2d  %s  want %s\n", $1, $9, want   # $9: status column
    if ($9 != want) bad++; n++
  }
  END { if (n != 16) print "expected 16 channels, got " n; exit (n == 16 && !bad) ? 0 : 1 }
' "$WORK/c.txt"
