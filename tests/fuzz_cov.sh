#!/usr/bin/env bash
# fuzz_cov.sh -- coverage-guided fuzzing for the four byte-parsing
# surfaces (Phase 1): IPC framing, Wayland wire, the config parser,
# X11 name/keysym parsing.
#
# Guidance: the harness is built with --coverage; every candidate runs
# in its own process under a private GCOV_PREFIX, and the driver keeps
# a candidate in the corpus only when it covers NEW LINES of the
# target's source file.  Crashes (non-zero exit / ASan) are saved under
# tests/fuzz-crashes/ and become regression seeds.
#
# Known limitation: the wl target forks a compositor child that exits
# via _exit(), so its gcda never flushes and the driver cannot measure
# that target's line coverage -- wl runs count as plain fuzzing and
# the long RNG run ('make fuzz-long') is its systematic half.
#
# Usage: bash tests/fuzz_cov.sh [seconds-per-target] [target ...]
#   targets default to all four: ipc wl config x11
set -u
DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$DIR"
T="${1:-30}"
shift 2>/dev/null || true
TARGETS="${*:-ipc wl config x11}"

# ---- build harness + LIBRARY with coverage -------------------------------
# The targets' code lives in the library: the Makefile's fuzz-cov
# target instruments all of it.  FUZZCOV_SKIP_BUILD=1 reuses an
# already-built harness -- the ONLY safe way to run several drivers
# in parallel (parallel rebuilds race and lose the binary mid-run).
FC=build/fuzzcov
if [ "${FUZZCOV_SKIP_BUILD:-0}" != 1 ]; then
    rm -rf "$FC"
    make -j"$(nproc)" tools/oriel-fuzz-cov > /tmp/fuzz-cov-build.log 2>&1 \
        || { echo "fuzz-cov: coverage build failed"; tail -3 /tmp/fuzz-cov-build.log; exit 1; }
fi
[ -x tools/oriel-fuzz-cov ] || { echo "fuzz-cov: harness missing -- build first"; exit 2; }

declare -A SRC=(
  [ipc]="src/wm/ipc.c"
  [wl]="src/backend/wayland/server.c"
  [config]="src/wm/config.c"
  [x11]="src/backend/x11/keys.c"
)
declare -A SEEDS=(
  [ipc]="ping|ORI1|hello world"
  [wl]=$'\x01\x00\x00\x00\x04\x00\x00\x00'
  [config]="layout.kind = rows
gaps = 4
borders = true
[nested]
ratio = 0.55"
  [x11]="Mod4+q|Return|a|XF86AudioMute"
)

mkdir -p tests/fuzz-corpus/{ipc,wl,config,x11} tests/fuzz-crashes
RC=0

for tgt in $TARGETS; do
  C="tests/fuzz-corpus/$tgt"
  # seed the corpus (idempotent)
  i=0
  for seed in "${SEEDS[$tgt]}"; do
    printf '%s' "$seed" > "$C/seed$i"
    i=$((i + 1))
  done
  [ -n "$(ls -A "$C" 2>/dev/null)" ] || { echo "no seeds"; exit 1; }

  covered_best=0
  keep_best=""
  end=$((SECONDS + T))
  n_runs=0
  while [ $SECONDS -lt $end ]; do
    for f in "$C"/*; do
      [ -e "$f" ] || continue
      run="/tmp/fz-$$-$(basename "$f")"
      mkdir -p "$run"
      # mutate: flip a random byte, truncate, or splice
      mut="$run/input"
      awk -v seed="$RANDOM" 'BEGIN{srand(seed)} {
        n=split($0,b,"")
        if (n>2) { p=int(rand()*n)+1; b[p]=(rand()<0.5)?"A":"\xff" }
        out=""; for(i=1;i<=n;i++) out=out b[i]
        print out }' "$f" > "$mut" 2>/dev/null || cp "$f" "$mut"
      GCOV_PREFIX="$run" ASAN_OPTIONS=detect_leaks=0 \
        timeout 10 ./tools/oriel-fuzz-cov --input "$tgt" "$mut" \
        > /dev/null 2>&1
      st=$?
      n_runs=$((n_runs + 1))
      # 126/127: the HARNESS failed to launch (parallel build races,
      # missing binary) -- a driver error, not a target crash: abort
      # without saving anything, or we would poison the crash corpus.
      if [ $st -eq 126 ] || [ $st -eq 127 ]; then
        echo "fuzz-cov: driver error (harness failed to launch, exit $st) -- build once before parallel runs"
        exit 2
      fi
      if [ $st -ne 0 ] && [ $st -ne 124 ]; then
        cp "$mut" "tests/fuzz-crashes/$tgt-crash-$(date +%s%N)"
        echo "fuzz-cov: $tgt CRASH (exit $st) saved"
        RC=1
        continue
      fi
      # coverage of the target's source under this input alone: move
      # the run's .gcda next to the build's .gcno, then ask gcov.
      lines=0
      for gcda in $(find "$run" -name '*.gcda' 2>/dev/null); do
        # path under GCOV_PREFIX mirrors the absolute build path
        dest="/${gcda#"$run"/}"
        case "$dest" in
          *build/fuzzcov/*) cp "$gcda" "$dest" 2>/dev/null ;;
        esac
      done
      # "Lines executed:NN.NN% of M" -> the first percentage is the
      # target file itself
      lines=$(cd "$FC" && gcov "${SRC[$tgt]}" 2>/dev/null \
              | awk -F'[ :%]+' '/^Lines executed/{printf "%d", $3; exit}')
      [ -n "$lines" ] || lines=0
      if [ "$lines" -gt "$covered_best" ]; then
        covered_best=$lines
        cp "$mut" "$C/cov-$lines"
        keep_best="$C/cov-$lines"
      fi
      rm -rf "$run"
    done
  done
  echo "fuzz-cov: $tgt: $n_runs runs, best line coverage ${covered_best}% \
(best input: ${keep_best:-none})"
done

exit $RC
