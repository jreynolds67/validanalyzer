#!/bin/bash
# Audit 3 (Dec 11 2026): accuracy checks on the Mac reference environment.
# Builds origin/main in a throwaway worktree (does not touch the checkout),
# reads the reference media, applies known impairments/delays, and writes
# results to build/audit3/results/. Read-only with respect to the repo.
set -u
R="$HOME/Documents/ValidAnalyzer"
A="$R/build/audit3"
OUT="$A/results"; mkdir -p "$OUT"
W="/tmp/va-audit3"
exec > >(tee "$OUT/run.log") 2>&1
cd "$R"
echo "== checkout state"; git status --short | head -20; git rev-parse --abbrev-ref HEAD; git log --oneline -1
git fetch -q origin main
if [ ! -d "$W" ]; then git worktree add --detach "$W" origin/main; else git -C "$W" checkout -q --detach origin/main; fi
git -C "$W" log --oneline -1
[ -e "$W/media" ] || ln -s "$R/media" "$W/media"
VEC=""; [ -d "$R/build/vectors" ] && VEC="-DVALID_VECTORS_DIR=$R/build/vectors"
cmake -S "$W/cpp" -B "$W/build/rel" -DCMAKE_BUILD_TYPE=Release $VEC >/dev/null && cmake --build "$W/build/rel" -j8 >/dev/null || { echo BUILD FAILED; exit 1; }
V="$W/build/rel/valid"
echo "== ctest"; (cd "$W/build/rel" && ctest -j4 --output-on-failure 2>&1 | tail -40) > "$OUT/ctest.txt"; tail -5 "$OUT/ctest.txt"
cd "$W"
echo "== media"; ls -la media/ | tee "$OUT/media_ls.txt"
# Plain reads of every VALID reference file.
for f in media/*.mov media/*.mxf; do
  [ -f "$f" ] || continue
  case "$f" in *lass*) continue;; esac
  b=$(basename "$f"); echo "-- analyze $b"
  "$V" analyze "$f" --log > "$OUT/analyze_$b.txt" 2>&1; tail -20 "$OUT/analyze_$b.txt"
done
# Known impairments and delays on the 720p reference (spec 8.2 / README table).
REF=media/valid_ref_720p5994.mov
T="$A/tmp"; mkdir -p "$T"
if [ -f "$REF" ]; then
  mk() { # name, ffmpeg args...
    local n=$1; shift
    ffmpeg -v error -y -i "$REF" "$@" "$T/$n.mov" && "$V" analyze "$T/$n.mov" --profile docs/profiles/valid8_720p5994.json --log > "$OUT/imp_$n.txt" 2>&1
    echo "-- $n"; tail -17 "$OUT/imp_$n.txt" | awk '{print $1,$2,$4,$8,$9}' | tr '\n' ';'; echo
  }
  V8="-c:v ffv1 -c:a pcm_s24le -map 0"
  mk base        $V8
  mk adelay5     -af "adelay=delays=5:all=1" $V8
  mk adelay20    -af "adelay=delays=20:all=1" $V8
  mk adelay100   -af "adelay=delays=100:all=1" $V8
  mk vdelay1     -vf "tpad=start=1:start_mode=clone" $V8
  mk vdelay2     -vf "tpad=start=2:start_mode=clone" $V8
  mk gamma22     -vf "lutyuv=y=gammaval(1/2.2)" $V8
  mk gamma045    -vf "lutyuv=y=gammaval(1/0.45)" $V8
  mk contrast05  -vf "eq=contrast=0.5" $V8
  mk level_m20   -af "volume=-20dB" $V8
fi
# Generator ground truth on this platform (same probe as the cloud).
cp "$(dirname "$0")/probe2.cpp" "$T/probe2.cpp"
L="$W/build/rel"
c++ -std=c++20 -O2 -I"$W/cpp/include" "$T/probe2.cpp" "$L/libvalid_gen.a" "$L/libvalid_core.a" -o "$T/probe2" && \
  PROFILES="$W/docs/profiles" "$T/probe2" sweep 720p59.94 7 0 none 0 12.5 > "$OUT/probe_720.txt" && \
  PROFILES="$W/docs/profiles" "$T/probe2" sweep 1080p59.94 7 0 none 0 12.5 > "$OUT/probe_1080.txt"
echo "== done"; ls "$OUT"
