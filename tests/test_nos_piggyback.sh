#!/usr/bin/env bash
# End-to-end verification of FR-36:
#   1. Piggyback snapshot on first real build (single compile, zero throwaway warmup)
#   2. Syntax error on first build: clean diagnostics, non-zero exit, no snapshot, no .fail poison
#   3. --clean + rebuild restores directly from nos-proj/<hash>/ with 0 re-warm and 0 mutable paths in meta.bin
#   4. Cross-project / variant warm snapshot reuse (restore-then-checkpoint chaining) & toolchain isolation
set -euo pipefail
unset MCJ_NOS_GC_THREADS MCJ_NOS_CI_THREADS MCJ_NOS_IC_UPGRADE

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MCJ="${MCJ:-$ROOT/build/mcj}"
JDK="${JAVA_HOME:-$HOME/.cache/mulingo-toolchain/jdk-17}"

if [[ ! -x "$MCJ" ]]; then
    echo "FAIL: mcj binary not found at $MCJ" >&2
    exit 1
fi
if [[ ! -x "$ROOT/build/mcj-nos" ]]; then
    echo "SKIP: mcj-nos not built (non-Linux x86_64 host)"
    exit 0
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/mcj-fr36-test.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

audit_meta_no_mutable() {
    local meta="$1"
    shift
    python3 - "$meta" "$@" <<'PY'
import os, struct, sys

meta_path = sys.argv[1]
forbids = [os.path.realpath(p).rstrip("/") for p in sys.argv[2:]]
data = open(meta_path, "rb").read()
if len(data) < 6504:
    raise SystemExit(f"FAIL: truncated meta.bin ({len(data)} bytes): {meta_path}")
magic = data[:8]
if magic != b"MCJNOS\x00\x03":
    raise SystemExit(f"FAIL: bad v3 magic {magic!r} in {meta_path}")
n_maps, n_files, n_runs, n_threads = struct.unpack_from("<iiii", data, 200)
cwd = data[220:220 + 4096].split(b"\x00", 1)[0].decode("utf-8", "replace")

def matches(path):
    for f in forbids:
        if path == f or path.startswith(f + "/"):
            return f
    return None

hit = matches(cwd)
if hit:
    raise SystemExit(f"FAIL: forbidden cwd {cwd!r} (prefix {hit!r}) in {meta_path}")

leaks = []
for i in range(n_files):
    off = 6504 + i * 4160
    path = data[off:off + 4096].split(b"\x00", 1)[0].decode("utf-8", "replace")
    if not path:
        continue
    hit = matches(path)
    if hit:
        leaks.append((path, hit))
if leaks:
    raise SystemExit(f"FAIL: mutable path(s) leaked in {meta_path}: {leaks}")
max_threads = int(os.environ.get("AUDIT_MAX_THREADS", "0"))
if max_threads > 0 and n_threads > max_threads:
    raise SystemExit(f"FAIL: thread count {n_threads} exceeds limit {max_threads} in {meta_path}")
print(f"meta.bin OK: {n_threads} threads, {n_files} files, {n_maps} maps, cwd={cwd}, 0 mutable leaks")
PY
}

hash_class_dir() {
    local dir="$1"
    (cd "$dir" && find . -type f -name '*.class' | sort | xargs sha256sum)
}

run_mcj() {
    JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE" "$@"
}

# =============================================================================
# Test 1: Syntax error on first build (no snapshot, no .fail poison) + recovery
# =============================================================================
echo "=== FR-36 Test 1: First-build syntax error does not poison .fail ==="
CACHE="$WORK/cache1"
mkdir -p "$CACHE" "$WORK/t1-proj/src" "$WORK/t1-out"
cat > "$WORK/t1-proj/src/Bad.kt" <<'EOF'
package t1
fun main() {
    val x: Int = "not-an-int"
    println(x)
}
EOF

err_rc=0
(cd "$WORK/t1-proj" && run_mcj env MCJ_NOS_PROJECT=1 "$MCJ" --no-android -d "$WORK/t1-out" "$WORK/t1-proj/src/Bad.kt") \
    >"$WORK/t1-err.out" 2>"$WORK/t1-err.err" || err_rc=$?
[[ "$err_rc" -ne 0 ]] || { echo "FAIL: expected non-zero exit on syntax/type error"; exit 1; }
grep -qiE "type mismatch|initializer type mismatch|e:" "$WORK/t1-err.out" "$WORK/t1-err.err" || {
    echo "FAIL: missing compiler error diagnostic"; cat "$WORK/t1-err.out" "$WORK/t1-err.err"; exit 1;
}
# Zero snapshots and zero .fail files must exist.
[[ -z "$(find "$CACHE/nos-proj" -name '*.fail' 2>/dev/null)" ]] || {
    echo "FAIL: .fail poison file created after user compile error"; find "$CACHE/nos-proj"; exit 1;
}
[[ -z "$(find "$CACHE/nos-proj" -name 'meta.bin' 2>/dev/null)" ]] || {
    echo "FAIL: snapshot created after failed compile"; find "$CACHE/nos-proj"; exit 1;
}

# Fix source and build again: must succeed AND save a piggyback snapshot in 1 compile!
cat > "$WORK/t1-proj/src/Bad.kt" <<'EOF'
package t1
fun main() {
    val x: Int = 42
    println("T1_OK:$x")
}
EOF
(cd "$WORK/t1-proj" && run_mcj env MCJ_NOS_PROJECT=1 "$MCJ" --no-android -d "$WORK/t1-out" "$WORK/t1-proj/src/Bad.kt") \
    >"$WORK/t1-ok.out" 2>"$WORK/t1-ok.err"
cat "$WORK/t1-ok.err"
grep -q "compiling Kotlin .* with piggyback snapshot" "$WORK/t1-ok.err"
grep -q "piggyback snapshot ready" "$WORK/t1-ok.err"
META1="$(find "$CACHE/nos-proj" -name 'meta.bin' | head -n 1)"
[[ -n "$META1" ]] || { echo "FAIL: no snapshot created after fixed build"; exit 1; }
audit_meta_no_mutable "$META1" "$WORK/t1-proj" "$WORK/t1-out" "$CACHE/cli-k2"

# Verify SHA-256 parity against MCJ_NOS=0
mkdir -p "$WORK/t1-ref"
(cd "$WORK/t1-proj" && run_mcj env MCJ_NOS=0 "$MCJ" --no-android -d "$WORK/t1-ref" "$WORK/t1-proj/src/Bad.kt") >/dev/null 2>&1
diff -u <(hash_class_dir "$WORK/t1-ref") <(hash_class_dir "$WORK/t1-out")
echo "Test 1 PASS (error -> no .fail -> fixed piggyback + SHA-256 parity)"

# =============================================================================
# Test 2: Cross-project warm reuse (restore-then-checkpoint chaining) & direct restore
# =============================================================================
echo "=== FR-36 Test 2: Cross-project warm snapshot reuse (restore-then-checkpoint) ==="
mkdir -p "$WORK/t2-proj/src" "$WORK/t2-out" "$WORK/t2-out2"
cat > "$WORK/t2-proj/src/Second.kt" <<'EOF'
package t2
data class PairSum(val a: Int, val b: Int) {
    fun sum(): Int = a + b
}
fun main() {
    println("T2_OK:" + PairSum(19, 23).sum())
}
EOF
(cd "$WORK/t2-proj" && run_mcj env MCJ_NOS_PROJECT=1 "$MCJ" --no-android -d "$WORK/t2-out" "$WORK/t2-proj/src/Second.kt") \
    >"$WORK/t2-b1.out" 2>"$WORK/t2-b1.err"
cat "$WORK/t2-b1.err"
grep -q "bootstrapping Kotlin .* build from warm snapshot" "$WORK/t2-b1.err"
grep -q "piggyback snapshot ready from warm base" "$WORK/t2-b1.err"

# Confirm 2 distinct snapshots exist in nos-proj/ and the new one has 0 mutable paths.
SNAP_COUNT="$(find "$CACHE/nos-proj" -name 'meta.bin' | wc -l)"
[[ "$SNAP_COUNT" -eq 2 ]] || { echo "FAIL: expected 2 snapshots in nos-proj/, got $SNAP_COUNT"; exit 1; }
for m in "$CACHE/nos-proj"/*/meta.bin; do
    audit_meta_no_mutable "$m" "$WORK/t1-proj" "$WORK/t1-out" "$WORK/t2-proj" "$WORK/t2-out" "$CACHE/cli-k2"
done

# Record meta.bin inodes; wipe outputs and rebuild t2-proj -> must restore directly with 0 re-warm!
INODES_BEFORE="$(stat -c '%i %n' "$CACHE/nos-proj"/*/meta.bin | sort)"
rm -rf "$WORK/t2-out" && mkdir -p "$WORK/t2-out"
(cd "$WORK/t2-proj" && run_mcj env MCJ_NOS_PROJECT=1 "$MCJ" --no-android -d "$WORK/t2-out" "$WORK/t2-proj/src/Second.kt") \
    >"$WORK/t2-b2.out" 2>"$WORK/t2-b2.err"
! grep -qE "piggyback snapshot|bootstrapping Kotlin" "$WORK/t2-b2.err" || {
    echo "FAIL: unexpected re-warm on direct restore"; cat "$WORK/t2-b2.err"; exit 1;
}
INODES_AFTER="$(stat -c '%i %n' "$CACHE/nos-proj"/*/meta.bin | sort)"
[[ "$INODES_BEFORE" == "$INODES_AFTER" ]] || { echo "FAIL: meta.bin inode changed on direct restore"; exit 1; }

# Verify SHA-256 parity on restored chained build too
mkdir -p "$WORK/t2-ref"
(cd "$WORK/t2-proj" && run_mcj env MCJ_NOS=0 "$MCJ" --no-android -d "$WORK/t2-ref" "$WORK/t2-proj/src/Second.kt") >/dev/null 2>&1
diff -u <(hash_class_dir "$WORK/t2-ref") <(hash_class_dir "$WORK/t2-out")

# Also test generic nos/ reuse -> project mode (CLI mode saves nos/, then new project reuses it!)
echo "=== FR-36 Test 3: Generic nos/ -> nos-proj/ warm reuse ==="
CACHE3="$WORK/cache3"
mkdir -p "$CACHE3" "$WORK/t3-cli" "$WORK/t3-proj/src" "$WORK/t3-out"
JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE3" MCJ_NOS_PROJECT=0 \
    "$MCJ" --no-android -d "$WORK/t3-cli" "$ROOT/tests/fixtures/KotlinCoreTest.kt" \
    >"$WORK/t3-cli.out" 2>"$WORK/t3-cli.err"
cat "$WORK/t3-cli.err"
grep -q "piggyback snapshot ready" "$WORK/t3-cli.err"
[[ "$(find "$CACHE3/nos" -name 'meta.bin' | wc -l)" -eq 1 ]]

cp "$WORK/t2-proj/src/Second.kt" "$WORK/t3-proj/src/Second.kt"
(cd "$WORK/t3-proj" && JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE3" MCJ_NOS_PROJECT=1 \
    "$MCJ" --no-android -d "$WORK/t3-out" "$WORK/t3-proj/src/Second.kt") \
    >"$WORK/t3-proj.out" 2>"$WORK/t3-proj.err"
cat "$WORK/t3-proj.err"
grep -q "bootstrapping Kotlin .* build from warm snapshot" "$WORK/t3-proj.err"
grep -q "piggyback snapshot ready from warm base" "$WORK/t3-proj.err"
[[ "$(find "$CACHE3/nos-proj" -name 'meta.bin' | wc -l)" -eq 1 ]]
for m in "$CACHE3/nos"/*/meta.bin "$CACHE3/nos-proj"/*/meta.bin; do
    audit_meta_no_mutable "$m" "$WORK/t3-cli" "$WORK/t3-proj" "$WORK/t3-out" "$CACHE3/cli-k2"
done

# =============================================================================
# Test 4: Full Android mcj.toml build + --clean + rebuild (when Android SDK present)
# =============================================================================
SDK_FOUND=""
for cand in "${ANDROID_HOME:-}" "${ANDROID_SDK_ROOT:-}" \
            "$HOME/.cache/classicmaclauncher-sdk" \
            "$HOME/.cache/mulingo-toolchain/android-sdk" \
            "$HOME/Android/Sdk"; do
    if [[ -n "$cand" && -d "$cand/platforms" && -d "$cand/build-tools" ]]; then
        SDK_FOUND="$cand"
        break
    fi
done

if [[ -n "$SDK_FOUND" ]]; then
    echo "=== FR-36 Test 4: Standalone Android mcj.toml piggyback + --clean + variant reuse ==="
    API_LVL="$(ls -1 "$SDK_FOUND/platforms" | sed -n 's/^android-//p' | sort -n | tail -n 1)"
    CACHE4="$WORK/cache4"
    PROJ4="$WORK/android-app"
    mkdir -p "$CACHE4" "$PROJ4/app/src/main/kotlin/com/example/fr36" "$PROJ4/app/src/main/res/values"
    cat > "$PROJ4/mcj.toml" <<EOF
[project]
name = "Fr36App"
application_id = "com.example.fr36"
namespace = "com.example.fr36"
compile_sdk = $API_LVL
min_sdk = 26
target_sdk = $API_LVL
version_code = 1
version_name = "1.0.0"
kotlin_version = "2.0.21"
jvm_target = "17"
compose = false
serialization = false
build_config = true

[sources]
main = ["app/src/main/kotlin"]
res = ["app/src/main/res"]
manifest = "app/src/main/AndroidManifest.xml"

[dependencies]
artifacts = ["org.jetbrains.kotlin:kotlin-stdlib:2.0.21"]
EOF
    cat > "$PROJ4/app/src/main/AndroidManifest.xml" <<'EOF'
<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android">
    <application android:label="@string/app_name">
        <activity android:name=".MainActivity" android:exported="true" />
    </application>
</manifest>
EOF
    cat > "$PROJ4/app/src/main/res/values/strings.xml" <<'EOF'
<?xml version="1.0" encoding="utf-8"?>
<resources>
    <string name="app_name">Fr36App</string>
</resources>
EOF
    cat > "$PROJ4/app/src/main/kotlin/com/example/fr36/MainActivity.kt" <<'EOF'
package com.example.fr36
import android.app.Activity
import android.os.Bundle

class MainActivity : Activity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val label = R.string.app_name
        val ver = BuildConfig.VERSION_NAME
        if (label == 0 || ver.isEmpty()) throw IllegalStateException()
    }
}
EOF

    # First build (debug): single cold piggyback compile, saves nos-proj/<hash1>/
    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE4" \
        "$MCJ" build "$PROJ4" >"$WORK/t4-b1.out" 2>"$WORK/t4-b1.err"
    cat "$WORK/t4-b1.err"
    grep -q "compiling Kotlin .* with piggyback snapshot" "$WORK/t4-b1.err"
    grep -q "piggyback snapshot ready" "$WORK/t4-b1.err"
    META4_DBG="$(find "$CACHE4/nos-proj" -name 'meta.bin' | head -n 1)"
    [[ -n "$META4_DBG" ]]
    audit_meta_no_mutable "$META4_DBG" "$PROJ4"
    DBG_INODE="$(stat -c '%i' "$META4_DBG")"

    # --clean + rebuild: must restore directly from META4_DBG with 0 re-warm!
    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE4" \
        "$MCJ" build "$PROJ4" --clean >"$WORK/t4-clean.out" 2>"$WORK/t4-clean.err"
    cat "$WORK/t4-clean.err"
    ! grep -qE "piggyback snapshot|bootstrapping Kotlin|stale" "$WORK/t4-clean.err" || {
        echo "FAIL: --clean triggered re-warm!"; exit 1;
    }
    [[ "$(stat -c '%i' "$META4_DBG")" == "$DBG_INODE" ]]

    # Variant build (--release): must bootstrap from debug snapshot & save its own nos-proj/<hash2>/
    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE4" \
        "$MCJ" build "$PROJ4" --release >"$WORK/t4-rel.out" 2>"$WORK/t4-rel.err"
    cat "$WORK/t4-rel.err"
    grep -q "bootstrapping Kotlin .* build from warm snapshot" "$WORK/t4-rel.err"
    grep -q "piggyback snapshot ready from warm base" "$WORK/t4-rel.err"
    [[ "$(find "$CACHE4/nos-proj" -name 'meta.bin' | wc -l)" -eq 2 ]]
    for m in "$CACHE4/nos-proj"/*/meta.bin; do
        audit_meta_no_mutable "$m" "$PROJ4"
    done
    echo "Test 4 PASS (Android mcj.toml piggyback + --clean 0 re-warm + --release warm reuse)"

    # Test 5: Toolchain isolation (enabling serialization plugin changes toolchain key -> must NOT
    # reuse the plugin-less snapshot; runs single cold piggyback instead).
    echo "=== FR-36 Test 5: Mismatched plugin toolchain is NOT reused ==="
    PROJ5="$WORK/android-app-ser"
    cp -a "$PROJ4" "$PROJ5"
    rm -rf "$PROJ5/app/build"
    sed -i 's/^serialization = false$/serialization = true/' "$PROJ5/mcj.toml"
    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE4" \
        "$MCJ" build "$PROJ5" >"$WORK/t5.out" 2>"$WORK/t5.err"
    cat "$WORK/t5.err"
    grep -q "compiling Kotlin .* with piggyback snapshot" "$WORK/t5.err"
    ! grep -q "bootstrapping Kotlin .* build from warm snapshot" "$WORK/t5.err" || {
        echo "FAIL: mismatched plugin snapshot was restored!"; exit 1;
    }
    grep -q "piggyback snapshot ready" "$WORK/t5.err"
    [[ "$(find "$CACHE4/nos-proj" -name 'meta.bin' | wc -l)" -eq 3 ]]
    for m in "$CACHE4/nos-proj"/*/meta.bin; do
        AUDIT_MAX_THREADS=32 audit_meta_no_mutable "$m" "$PROJ4" "$PROJ5"
    done
    echo "Test 5 PASS (mismatched plugin toolchain isolated -> clean cold piggyback)"

    # =========================================================================
    # Test 6: FR-37a Ergonomic GC/JIT thread clamping + env override isolation
    # =========================================================================
    echo "=== FR-37a Test 6: GC/JIT thread clamping, key isolation & invalid env fallback ==="
    DBG_KEY="${META4_DBG%/meta.bin}.key"
    grep -q -- "-XX:ParallelGCThreads=2" "$DBG_KEY" || {
        echo "FAIL: default key missing -XX:ParallelGCThreads=2"; cat "$DBG_KEY"; exit 1;
    }
    grep -q -- "-XX:CICompilerCount=2" "$DBG_KEY" || {
        echo "FAIL: default key missing -XX:CICompilerCount=2"; cat "$DBG_KEY"; exit 1;
    }
    AUDIT_MAX_THREADS=32 audit_meta_no_mutable "$META4_DBG" "$PROJ4"

    # Override MCJ_NOS_GC_THREADS / MCJ_NOS_CI_THREADS -> must create an isolated snapshot
    # (not reuse the gc=2/ci=2 snapshot) and embed the overridden flags in its .key.
    CACHE6="$WORK/cache6"
    PROJ6="$WORK/android-app-tune"
    cp -a "$PROJ4" "$PROJ6"
    rm -rf "$PROJ6/app/build"
    mkdir -p "$CACHE6"
    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE6" \
        "$MCJ" build "$PROJ6" --no-dex >"$WORK/t6-def.out" 2>"$WORK/t6-def.err"
    META6_DEF="$(find "$CACHE6/nos-proj" -name 'meta.bin' | head -n 1)"
    [[ -n "$META6_DEF" ]]
    AUDIT_MAX_THREADS=32 audit_meta_no_mutable "$META6_DEF" "$PROJ6"

    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE6" \
        MCJ_NOS_GC_THREADS=4 MCJ_NOS_CI_THREADS=3 \
        "$MCJ" build "$PROJ6" --clean --no-dex >"$WORK/t6-ovr.out" 2>"$WORK/t6-ovr.err"
    cat "$WORK/t6-ovr.err"
    grep -q "compiling Kotlin .* with piggyback snapshot" "$WORK/t6-ovr.err"
    ! grep -q "bootstrapping Kotlin .* build from warm snapshot" "$WORK/t6-ovr.err" || {
        echo "FAIL: mismatched GC/CI thread snapshot was reused as warm base!"; exit 1;
    }
    [[ "$(find "$CACHE6/nos-proj" -name 'meta.bin' | wc -l)" -eq 2 ]]
    META6_OVR="$(find "$CACHE6/nos-proj" -name 'meta.bin' | grep -vxF "$META6_DEF" | head -n 1)"
    [[ -n "$META6_OVR" ]]
    OVR_KEY="${META6_OVR%/meta.bin}.key"
    grep -q -- "-XX:ParallelGCThreads=4" "$OVR_KEY"
    grep -q -- "-XX:CICompilerCount=3" "$OVR_KEY"
    AUDIT_MAX_THREADS=36 audit_meta_no_mutable "$META6_OVR" "$PROJ6"

    # Invalid env values (including boundary values 257, -1, trailing junk) must warn and
    # fall back to defaults (restoring META6_DEF directly).
    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE6" \
        MCJ_NOS_GC_THREADS=bad MCJ_NOS_CI_THREADS=1 \
        "$MCJ" build "$PROJ6" --clean --no-dex >"$WORK/t6-inv.out" 2>"$WORK/t6-inv.err"
    grep -q "ignoring invalid MCJ_NOS_GC_THREADS" "$WORK/t6-inv.err"
    grep -q "ignoring invalid MCJ_NOS_CI_THREADS" "$WORK/t6-inv.err"
    ! grep -q "piggyback snapshot" "$WORK/t6-inv.err" || {
        echo "FAIL: invalid env fallback did not reuse default snapshot"; cat "$WORK/t6-inv.err"; exit 1;
    }

    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE6" \
        MCJ_NOS_GC_THREADS=257 MCJ_NOS_CI_THREADS=-1 \
        "$MCJ" build "$PROJ6" --clean --no-dex >"$WORK/t6-inv2.out" 2>"$WORK/t6-inv2.err"
    grep -q "ignoring invalid MCJ_NOS_GC_THREADS='257'" "$WORK/t6-inv2.err"
    grep -q "ignoring invalid MCJ_NOS_CI_THREADS='-1'" "$WORK/t6-inv2.err"
    ! grep -q "piggyback snapshot" "$WORK/t6-inv2.err"

    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE6" \
        MCJ_NOS_CI_THREADS=2abc \
        "$MCJ" build "$PROJ6" --clean --no-dex >"$WORK/t6-inv3.out" 2>"$WORK/t6-inv3.err"
    grep -q "ignoring invalid MCJ_NOS_CI_THREADS='2abc'" "$WORK/t6-inv3.err"
    ! grep -q "piggyback snapshot" "$WORK/t6-inv3.err"

    # Explicit 0 omits both flags and creates a distinct isolated snapshot key.
    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE6" \
        MCJ_NOS_GC_THREADS=0 MCJ_NOS_CI_THREADS=0 \
        "$MCJ" build "$PROJ6" --clean --no-dex >"$WORK/t6-zero.out" 2>"$WORK/t6-zero.err"
    grep -q "compiling Kotlin .* with piggyback snapshot" "$WORK/t6-zero.err"
    [[ "$(find "$CACHE6/nos-proj" -name 'meta.bin' | wc -l)" -eq 3 ]]
    META6_ZERO="$(find "$CACHE6/nos-proj" -name 'meta.bin' | grep -vxF "$META6_DEF" | grep -vxF "$META6_OVR" | head -n 1)"
    [[ -n "$META6_ZERO" ]]
    ZERO_KEY="${META6_ZERO%/meta.bin}.key"
    ! grep -q -- "-XX:ParallelGCThreads=" "$ZERO_KEY" || {
        echo "FAIL: =0 key unexpectedly contains -XX:ParallelGCThreads="; cat "$ZERO_KEY"; exit 1;
    }
    ! grep -q -- "-XX:CICompilerCount=" "$ZERO_KEY" || {
        echo "FAIL: =0 key unexpectedly contains -XX:CICompilerCount="; cat "$ZERO_KEY"; exit 1;
    }
    echo "Test 6 PASS (GC=2/CI=2 default clamping, =0 omission, key isolation, invalid/boundary env fallback)"

    # =========================================================================
    # Test 7: Lazy 1-edit incremental snapshot upgrade (gen=0 -> gen=1)
    # =========================================================================
    echo "=== Test 7: Lazy 1-edit incremental snapshot upgrade (gen=0 -> gen=1) ==="
    CACHE7="$WORK/cache7"
    PROJ7="$WORK/android-app-ic"
    cp -a "$PROJ4" "$PROJ7"
    rm -rf "$PROJ7/app/build"
    mkdir -p "$CACHE7"

    # Build #0 (clean): creates gen=0 snapshot (no .ic marker yet)
    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE7" \
        "$MCJ" build "$PROJ7" --no-dex >"$WORK/t7-b0.out" 2>"$WORK/t7-b0.err"
    META7="$(find "$CACHE7/nos-proj" -name 'meta.bin' | head -n 1)"
    [[ -n "$META7" ]]
    IC7="${META7%/meta.bin}.ic"
    [[ ! -e "$IC7" ]] || { echo "FAIL: .ic marker should not exist after clean gen=0 build"; exit 1; }
    GEN0_INODE="$(stat -c '%i' "$META7")"
    AUDIT_MAX_THREADS=32 audit_meta_no_mutable "$META7" "$PROJ7"

    # Edit #1a (compile error): must fail cleanly, preserve gen=0 inode, and NOT create .ic
    cp "$PROJ7/app/src/main/kotlin/com/example/fr36/MainActivity.kt" "$WORK/MainActivity.orig.kt"
    cat > "$PROJ7/app/src/main/kotlin/com/example/fr36/MainActivity.kt" <<'EOF'
package com.example.fr36
import android.app.Activity
import android.os.Bundle
class MainActivity : Activity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        val bad: Int = "broken"
    }
}
EOF
    t7_err=0
    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE7" \
        "$MCJ" build "$PROJ7" --no-dex >"$WORK/t7-err.out" 2>"$WORK/t7-err.err" || t7_err=$?
    [[ "$t7_err" -ne 0 ]] || { echo "FAIL: expected compile error on broken edit #1a"; exit 1; }
    [[ "$(stat -c '%i' "$META7")" == "$GEN0_INODE" ]] || { echo "FAIL: gen=0 replaced on failed edit"; exit 1; }
    [[ ! -e "$IC7" ]] || { echo "FAIL: .ic marker written after failed edit"; exit 1; }

    # Plant simulated crashed upgrade scratch dirs (same-hash + orphaned dead-PID hash) before edit #1b;
    # the upgrade swap / prune must reclaim stale upg-<hash>-<pid> and old-<hash>-<pid> dirs cleanly.
    HASH7="$(basename "$(dirname "$META7")")"
    STALE_UPG_SAME="$CACHE7/nos-proj/upg-${HASH7}-99999999"
    STALE_OLD_ORPHAN="$CACHE7/nos-proj/old-deadbeefdeadbeefdeadbeefdeadbeef-99999999"
    mkdir -p "$STALE_UPG_SAME" "$STALE_OLD_ORPHAN"
    printf 'stale\n' > "$STALE_UPG_SAME/dummy"
    printf 'stale\n' > "$STALE_OLD_ORPHAN/dummy"

    # Edit #1b (first valid incremental edit): upgrades gen=0 -> gen=1 cleanly in 1 run!
    cat > "$PROJ7/app/src/main/kotlin/com/example/fr36/MainActivity.kt" <<'EOF'
package com.example.fr36
import android.app.Activity
import android.os.Bundle
class MainActivity : Activity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val label = R.string.app_name
        val ver = BuildConfig.VERSION_NAME
        val tag = 1
        if (label == 0 || ver.isEmpty() || tag < 0) throw IllegalStateException()
    }
}
EOF
    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE7" \
        "$MCJ" build "$PROJ7" --no-dex >"$WORK/t7-e1.out" 2>"$WORK/t7-e1.err"
    cat "$WORK/t7-e1.err"
    grep -q "upgraded snapshot with incremental warmup" "$WORK/t7-e1.err"
    [[ -f "$IC7" ]] || { echo "FAIL: .ic marker missing after gen=1 upgrade"; exit 1; }
    GEN1_INODE="$(stat -c '%i' "$META7")"
    [[ "$GEN1_INODE" != "$GEN0_INODE" ]] || { echo "FAIL: meta.bin inode did not update on gen=1 upgrade"; exit 1; }
    [[ ! -e "$STALE_UPG_SAME" ]] || { echo "FAIL: stale same-hash upg-* dir not pruned"; exit 1; }
    [[ ! -e "$STALE_OLD_ORPHAN" ]] || { echo "FAIL: stale orphan old-* dir not pruned"; exit 1; }
    AUDIT_MAX_THREADS=32 audit_meta_no_mutable "$META7" "$PROJ7"

    # Edit #2: restores directly from gen=1 (must NOT upgrade again!)
    sed -i 's/val tag = 1/val tag = 2/' "$PROJ7/app/src/main/kotlin/com/example/fr36/MainActivity.kt"
    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE7" \
        "$MCJ" build "$PROJ7" --no-dex >"$WORK/t7-e2.out" 2>"$WORK/t7-e2.err"
    ! grep -qE "upgraded snapshot|piggyback snapshot|bootstrapping Kotlin" "$WORK/t7-e2.err" || {
        echo "FAIL: edit #2 triggered unexpected re-upgrade"; cat "$WORK/t7-e2.err"; exit 1;
    }
    [[ "$(stat -c '%i' "$META7")" == "$GEN1_INODE" ]] || { echo "FAIL: gen=1 inode changed on edit #2"; exit 1; }

    # --clean rebuild from gen=1: 0 re-warm, inode unchanged, SHA-256 parity vs MCJ_NOS=0
    cp "$WORK/MainActivity.orig.kt" "$PROJ7/app/src/main/kotlin/com/example/fr36/MainActivity.kt"
    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE7" \
        "$MCJ" build "$PROJ7" --clean --no-dex >"$WORK/t7-cln.out" 2>"$WORK/t7-cln.err"
    ! grep -qE "upgraded snapshot|piggyback snapshot|bootstrapping Kotlin|stale" "$WORK/t7-cln.err" || {
        echo "FAIL: --clean from gen=1 triggered re-warm"; cat "$WORK/t7-cln.err"; exit 1;
    }
    [[ "$(stat -c '%i' "$META7")" == "$GEN1_INODE" ]]
    HASH_GEN1="$(hash_class_dir "$PROJ7/app/build/mcj/debug/classes")"
    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE7" MCJ_NOS=0 \
        "$MCJ" build "$PROJ7" --clean --no-dex >/dev/null 2>&1
    HASH_REF7="$(hash_class_dir "$PROJ7/app/build/mcj/debug/classes")"
    diff -u <(printf '%s\n' "$HASH_REF7") <(printf '%s\n' "$HASH_GEN1")

    # Opt-out check: MCJ_NOS_IC_UPGRADE=0 keeps gen=0 intact on incremental edit, and
    # prune_nos_images sweeps stale upg-*/old-* dirs left behind by a crashed upgrade.
    rm -rf "$CACHE7/nos-proj" "$PROJ7/app/build"
    STALE_PRUNE_UPG="$CACHE7/nos-proj/upg-cafebabecafebabecafebabecafebabe-99999999"
    mkdir -p "$STALE_PRUNE_UPG"
    printf 'stale\n' > "$STALE_PRUNE_UPG/dummy"
    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE7" MCJ_NOS_IC_UPGRADE=0 \
        "$MCJ" build "$PROJ7" --no-dex >/dev/null 2>&1
    [[ ! -e "$STALE_PRUNE_UPG" ]] || { echo "FAIL: prune_nos_images did not sweep stale upg-* dir"; exit 1; }
    META7_OFF="$(find "$CACHE7/nos-proj" -name 'meta.bin' | head -n 1)"
    OFF_INODE="$(stat -c '%i' "$META7_OFF")"
    sed -i 's/val label = R.string.app_name/val label = R.string.app_name + 0/' \
        "$PROJ7/app/src/main/kotlin/com/example/fr36/MainActivity.kt"
    ANDROID_HOME="$SDK_FOUND" JAVA_HOME="$JDK" MCJ_CACHE_DIR="$CACHE7" MCJ_NOS_IC_UPGRADE=0 \
        "$MCJ" build "$PROJ7" --no-dex >"$WORK/t7-off.out" 2>"$WORK/t7-off.err"
    ! grep -q "upgraded snapshot" "$WORK/t7-off.err"
    [[ "$(stat -c '%i' "$META7_OFF")" == "$OFF_INODE" ]]
    [[ ! -e "${META7_OFF%/meta.bin}.ic" ]]
    echo "Test 7 PASS (lazy 1-edit gen=0->gen=1 upgrade, error safety, no loop, --clean parity, opt-out)"
else
    echo "SKIP Test 4-7: Android SDK not found"
fi

echo "ALL_FR36_NOS_PIGGYBACK_TESTS_OK"
