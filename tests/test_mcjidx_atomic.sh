#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MCJ="${MCJ_BIN:-$ROOT/build/mcj}"
PROCS="${MCJIDX_STRESS_PROCS:-16}"
ROUNDS="${MCJIDX_STRESS_ROUNDS:-3}"

if [[ ! -x "$MCJ" ]]; then
    echo "FAIL: mcj binary not found at $MCJ" >&2
    exit 1
fi

FIXTURE="$ROOT/tests/fixtures/SampleAndroidActivity.java"
ANDROID_JAR=""
for cand in \
    "${ANDROID_HOME:-}/platforms/android-35/android.jar" \
    "$HOME/.cache/classicmaclauncher-sdk/platforms/android-35/android.jar"; do
    if [[ -n "$cand" && -f "$cand" ]]; then
        ANDROID_JAR="$cand"
        break
    fi
done

if [[ -z "$ANDROID_JAR" ]]; then
    FIXTURE="$ROOT/tests/fixtures/CoreTest.java"
fi

BASE_TMP="${MCJIDX_TMP_DIR:-/tmp/mcj-fr27-idx}"
mkdir -p "$BASE_TMP"
WORK="$(mktemp -d "$BASE_TMP/stress.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

for round in $(seq 1 "$ROUNDS"); do
    CACHE="$WORK/r$round-cache"
    mkdir -p "$CACHE"
    pids=()
    for i in $(seq 1 "$PROCS"); do
        OUT="$WORK/r$round-out-$i"
        mkdir -p "$OUT"
        if [[ -n "$ANDROID_JAR" ]]; then
            nice -n19 env MCJ_CACHE_DIR="$CACHE" "$MCJ" --no-android -cp "$ANDROID_JAR" -d "$OUT" "$FIXTURE" \
                >"$WORK/r$round-$i.log" 2>&1 &
        else
            nice -n19 env MCJ_CACHE_DIR="$CACHE" "$MCJ" --no-android -d "$OUT" "$FIXTURE" \
                >"$WORK/r$round-$i.log" 2>&1 &
        fi
        pids+=($!)
    done

    fail=0
    for pid in "${pids[@]}"; do
        if ! wait "$pid"; then
            fail=1
        fi
    done
    if [[ "$fail" -ne 0 ]]; then
        echo "FAIL: round $round had failing mcj worker(s)" >&2
        tail -n 20 "$WORK/r$round-"*.log >&2 || true
        exit 1
    fi

    # Verify zero leftover temp files and valid MCJ1 magic on every .mcjidx.
    tmps="$(find "$CACHE" -name '*.tmp.*' | wc -l)"
    if [[ "$tmps" -ne 0 ]]; then
        echo "FAIL: round $round left $tmps .tmp.* file(s)" >&2
        find "$CACHE" -name '*.tmp.*' >&2
        exit 1
    fi

    idx_count="$(python3 - "$CACHE" <<'PY'
import glob, os, struct, sys
cache = sys.argv[1]
files = sorted(glob.glob(os.path.join(cache, "*.mcjidx")))
if not files:
    raise SystemExit("no .mcjidx files created")
for path in files:
    data = open(path, "rb").read()
    if len(data) < 16:
        raise SystemExit(f"truncated .mcjidx: {path} ({len(data)} bytes)")
    magic, sig, nclasses = struct.unpack_from("<IQI", data, 0)
    if magic != 0x4D434A31:
        raise SystemExit(f"bad magic in {path}: {magic:#x}")
    if nclasses == 0:
        raise SystemExit(f"empty class list in {path}")
print(len(files))
PY
)"
    # Warm follow-up compile must succeed using the published .mcjidx files.
    WARM_OUT="$WORK/r$round-warm"
    mkdir -p "$WARM_OUT"
    if [[ -n "$ANDROID_JAR" ]]; then
        nice -n19 env MCJ_CACHE_DIR="$CACHE" "$MCJ" --no-android -cp "$ANDROID_JAR" -d "$WARM_OUT" "$FIXTURE"
    else
        nice -n19 env MCJ_CACHE_DIR="$CACHE" "$MCJ" --no-android -d "$WARM_OUT" "$FIXTURE"
    fi
    echo "[PASS] round $round/$ROUNDS: $PROCS/$PROCS ok, $idx_count valid .mcjidx file(s), 0 leftover .tmp.*"
done

echo "ALL_MCJIDX_ATOMIC_TESTS_OK"
