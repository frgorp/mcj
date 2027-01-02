#!/usr/bin/env bash
set -euo pipefail

unset _JAVA_OPTIONS || true

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
MCJ="${MCJ:-$ROOT/build/mcj}"
if [ ! -x "$MCJ" ]; then
    echo "FAIL: mcj binary not found at $MCJ (build first)" >&2
    exit 1
fi

JAVA_BIN="${JAVA_HOME:+$JAVA_HOME/bin/java}"
JAVAC_BIN="${JAVA_HOME:+$JAVA_HOME/bin/javac}"
if [ -z "$JAVA_BIN" ] || [ ! -x "$JAVA_BIN" ]; then
    JAVA_BIN="$(command -v java)"
    JAVAC_BIN="$(command -v javac)"
fi

detect_tool() {
    local env_val="$1"; shift
    if [ -n "$env_val" ] && [ -x "$env_val" ]; then
        echo "$env_val"
        return 0
    fi
    for cand in "$@"; do
        if command -v "$cand" >/dev/null 2>&1; then
            command -v "$cand"
            return 0
        fi
    done
    local base="$1"
    local found=""
    for d in /usr/lib/llvm-*/bin; do
        [ -x "$d/$base" ] && found="$d/$base"
    done
    if [ -n "$found" ]; then
        echo "$found"
        return 0
    fi
    return 1
}

CLANGXX="$(detect_tool "${MCJ_CLANGXX:-}" clang++ clang++-21 clang++-20 clang++-19 clang++-18 clang++-17)"
CLANG="$(detect_tool "${MCJ_CLANG:-}" clang clang-21 clang-20 clang-19 clang-18 clang-17)"
READOBJ="$(detect_tool "${LLVM_READOBJ:-}" llvm-readobj llvm-readobj-21 llvm-readobj-20 llvm-readobj-19 llvm-readobj-18 llvm-readobj-17)"
NM_TOOL="$(detect_tool "${LLVM_NM:-}" llvm-nm llvm-nm-21 llvm-nm-20 llvm-nm-19 llvm-nm-18 llvm-nm-17)"
AR_TOOL="$(detect_tool "${LLVM_AR:-}" llvm-ar ar)"

GCC_DIR_FLAG=""
for base in /usr/lib/gcc/x86_64-linux-gnu /usr/lib/gcc/aarch64-linux-gnu; do
    [ -d "$base" ] || continue
    best_v=0
    best_d=""
    for d in "$base"/*; do
        [ -d "$d" ] || continue
        v="$(basename "$d")"
        case "$v" in
            *[!0-9]*|"") continue ;;
        esac
        if [ -f "/usr/include/c++/$v/atomic" ] && [ "$v" -gt "$best_v" ]; then
            best_v="$v"
            best_d="$d"
        fi
    done
    if [ -n "$best_d" ]; then
        GCC_DIR_FLAG="--gcc-install-dir=$best_d"
        break
    fi
done

WORK="$(mktemp -d "${TMPDIR:-/tmp}/mcj-nolink-test.XXXXXX")"
cleanup() { rm -rf "$WORK"; }
trap cleanup EXIT

export MCJ_CACHE_DIR="$WORK/cache"
mkdir -p "$MCJ_CACHE_DIR" "$WORK/cls" "$WORK/src" "$WORK/out"

PASS_COUNT=0
ok() {
    PASS_COUNT=$((PASS_COUNT + 1))
    echo "[PASS] $1"
}

expect_exit2() {
    local label="$1"; shift
    set +e
    "$@" >/dev/null 2>"$WORK/err.log"
    local rc=$?
    set -e
    if [ "$rc" -ne 2 ]; then
        echo "FAIL: $label expected exit 2, got $rc" >&2
        cat "$WORK/err.log" >&2 || true
        exit 1
    fi
    ok "$label (exit 2)"
}

verify_manifest_and_objs() {
    local manifest="$1"
    local expect_gc="$2"
    local expect_entry="$3"
    local expect_min_objs="$4"

    python3 -m json.tool "$manifest" >/dev/null
    python3 - "$manifest" "$expect_gc" "$expect_entry" "$expect_min_objs" <<'PY'
import json, os, sys
path, exp_gc, exp_entry, min_objs = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
with open(path) as f:
    m = json.load(f)
required = ["version", "target", "gc", "main_class", "entry_symbol",
            "runtime_so", "objects", "native_libs", "system_libs", "link_args"]
for k in required:
    assert k in m, f"missing key {k} in {path}"
assert m["version"] == 1, f"unexpected version {m['version']}"
assert m["target"] == "host", f"unexpected target {m['target']}"
assert m["gc"] == exp_gc, f"expected gc={exp_gc}, got {m['gc']}"
assert m["entry_symbol"] == exp_entry, f"expected entry={exp_entry}, got {m['entry_symbol']}"
assert os.path.isfile(m["runtime_so"]), f"missing runtime_so: {m['runtime_so']}"
assert len(m["objects"]) >= min_objs, f"expected >= {min_objs} objects, got {len(m['objects'])}"
for o in m["objects"]:
    assert os.path.isabs(o) and os.path.isfile(o), f"invalid object path: {o}"
for lib in m["native_libs"]:
    assert os.path.isabs(lib) and os.path.isfile(lib), f"invalid native_lib path: {lib}"
assert "-lz" in m["system_libs"], f"missing -lz in system_libs: {m['system_libs']}"
assert "-lpthread" in m["system_libs"], f"missing -lpthread in system_libs"
assert "-ldl" in m["system_libs"], f"missing -ldl in system_libs"
assert "-lm" in m["system_libs"], f"missing -lm in system_libs"
PY

    local rt_so
    rt_so="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["runtime_so"])' "$manifest")"
    local f_rt
    f_rt="$(file "$rt_so")"
    echo "$f_rt" | grep -q 'ELF .* shared object' || { echo "FAIL: runtime_so is not ELF shared object: $f_rt" >&2; exit 1; }
    "$READOBJ" -d "$rt_so" | grep -q 'libgcc_s\.so' || { echo "FAIL: runtime_so missing DT_NEEDED libgcc_s.so" >&2; exit 1; }

    local obj
    while IFS= read -r obj; do
        local f_obj
        f_obj="$(file "$obj")"
        echo "$f_obj" | grep -q 'ELF .* relocatable' || { echo "FAIL: $obj is not ELF relocatable: $f_obj" >&2; exit 1; }
        local tls_relocs
        tls_relocs="$("$READOBJ" -r "$obj" | grep -E 'TPOFF|TLSGD|GOTTPOFF|DTPMOD|TLSLD' || true)"
        if [ -n "$tls_relocs" ]; then
            echo "FAIL: native ELF TLS relocations in $obj:" >&2
            echo "$tls_relocs" >&2
            exit 1
        fi
        local emutls_undefs
        emutls_undefs="$("$NM_TOOL" -u "$obj" | grep -E '__emutls_v\.' || true)"
        if [ -n "$emutls_undefs" ]; then
            echo "FAIL: undefined __emutls_v.* symbols in $obj:" >&2
            echo "$emutls_undefs" >&2
            exit 1
        fi
        local hidden_syms
        hidden_syms="$("$READOBJ" --symbols "$obj" | python3 -c '
import sys
cur = {}
bad = []
for line in sys.stdin:
    s = line.strip()
    if s == "Symbol {":
        cur = {}
    elif s == "}":
        if cur.get("Other") == "STV_HIDDEN" and cur.get("Binding") in ("Global", "Weak"):
            bad.append(cur.get("Name", "?"))
    elif ":" in s:
        k, v = s.split(":", 1)
        cur[k.strip()] = v.strip().split()[0] if v.strip() else ""
for b in bad:
    print(b)
')"
        if [ -n "$hidden_syms" ]; then
            echo "FAIL: STV_HIDDEN global/weak symbols in $obj:" >&2
            echo "$hidden_syms" >&2
            exit 1
        fi
    done < <(python3 -c 'import json,sys; print("\n".join(json.load(open(sys.argv[1]))["objects"]))' "$manifest")
}

link_from_manifest() {
    local manifest="$1"
    local out_bin="$2"
    shift 2
    local extra_objs=("$@")
    python3 - "$manifest" "$out_bin" "$CLANGXX" "$GCC_DIR_FLAG" "${extra_objs[@]}" <<'PY'
import json, os, subprocess, sys
manifest_path, out_bin, clangxx, gcc_flag = sys.argv[1:5]
extra = sys.argv[5:]
with open(manifest_path) as f:
    m = json.load(f)
rt_so = m["runtime_so"]
rt_dir = os.path.dirname(rt_so)
cmd = [clangxx]
if gcc_flag:
    cmd.append(gcc_flag)
cmd.extend(extra)
cmd.extend(m["objects"])
for lib in m["native_libs"]:
    if lib.endswith(".a"):
        cmd.extend(["-Wl,--whole-archive", lib, "-Wl,--no-whole-archive"])
    else:
        cmd.append(lib)
cmd.append(rt_so)
cmd.append(f"-Wl,-rpath,{rt_dir}")
for lib in m["native_libs"]:
    if ".so" in os.path.basename(lib):
        cmd.append(f"-Wl,-rpath,{os.path.dirname(lib)}")
cmd.extend(m["system_libs"])
cmd.extend(m["link_args"])
cmd.extend(["-o", out_bin])
subprocess.check_call(cmd)
PY
}

# 1. Compile test fixtures with javac
"$JAVAC_BIN" -d "$WORK/cls" \
    "$ROOT/tests/fixtures/CoreTest.java" \
    "$ROOT/tests/fixtures/OopAndLambdaTest.java"

CORE_JVM="$("$JAVA_BIN" -cp "$WORK/cls" test.CoreTest)"
OOP_JVM="$("$JAVA_BIN" -cp "$WORK/cls" test.OopAndLambdaTest)"

# 2. Incompatible flag rejections (exit 2)
expect_exit2 "reject --no-link --shared" "$MCJ" aot "$WORK/cls" --main test.CoreTest --no-link --shared -o "$WORK/out/bad1"
expect_exit2 "reject --no-link --target windows-x86_64" "$MCJ" aot "$WORK/cls" --main test.CoreTest --no-link --target windows-x86_64 -o "$WORK/out/bad2"
expect_exit2 "reject --no-link --target android-arm64" "$MCJ" aot "$WORK/cls" --main test.CoreTest --no-link --target android-arm64 -o "$WORK/out/bad3"
expect_exit2 "reject --no-link --plugin-host" "$MCJ" aot "$WORK/cls" --main test.CoreTest --no-link --plugin-host "$WORK/fake.mcjhost" -o "$WORK/out/bad4"
expect_exit2 "reject --no-link --emit-llvm" "$MCJ" aot "$WORK/cls" --main test.CoreTest --no-link --emit-llvm -o "$WORK/out/bad5"
expect_exit2 "reject mcj --no-link without --native" "$MCJ" --no-link --no-android "$ROOT/tests/fixtures/CoreTest.java"

# 3. CoreTest: default/stw (-o dir), all/stw (-o path.json), all/none (-o manifest.json), mcj --native --no-link
"$MCJ" aot "$WORK/cls" --main test.CoreTest --no-link --aot-opt=default --gc=stw -O1 -o "$WORK/out/core_def_stw" >/dev/null
verify_manifest_and_objs "$WORK/out/core_def_stw/manifest.json" stw main 1
link_from_manifest "$WORK/out/core_def_stw/manifest.json" "$WORK/out/core_def_stw_bin"
[ "$("$WORK/out/core_def_stw_bin")" = "$CORE_JVM" ] || { echo "FAIL: core_def_stw mismatch" >&2; exit 1; }
ok "CoreTest --no-link default/stw (-o dir) MATCH_JVM"

"$MCJ" aot "$WORK/cls" --main test.CoreTest --no-link --aot-opt=all --gc=stw -O1 -o "$WORK/out/core_all_stw.json" >/dev/null
verify_manifest_and_objs "$WORK/out/core_all_stw.json" stw main 1
link_from_manifest "$WORK/out/core_all_stw.json" "$WORK/out/core_all_stw_bin"
[ "$("$WORK/out/core_all_stw_bin")" = "$CORE_JVM" ] || { echo "FAIL: core_all_stw mismatch" >&2; exit 1; }
ok "CoreTest --no-link all/stw (-o path.json) MATCH_JVM"

"$MCJ" aot "$WORK/cls" --main test.CoreTest --no-link --aot-opt=all --gc=none -O1 -o "$WORK/out/core_none/manifest.json" >/dev/null
verify_manifest_and_objs "$WORK/out/core_none/manifest.json" none main 1
link_from_manifest "$WORK/out/core_none/manifest.json" "$WORK/out/core_none_bin"
[ "$("$WORK/out/core_none_bin")" = "$CORE_JVM" ] || { echo "FAIL: core_none mismatch" >&2; exit 1; }
ok "CoreTest --no-link all/none (-o manifest.json) MATCH_JVM"

"$MCJ" --no-android --native "$WORK/out/cli_native_nolink" --no-link --aot-opt=all --gc=stw -O1 "$ROOT/tests/fixtures/CoreTest.java" >/dev/null
verify_manifest_and_objs "$WORK/out/cli_native_nolink/manifest.json" stw main 1
link_from_manifest "$WORK/out/cli_native_nolink/manifest.json" "$WORK/out/cli_native_nolink_bin"
[ "$("$WORK/out/cli_native_nolink_bin")" = "$CORE_JVM" ] || { echo "FAIL: mcj --native --no-link mismatch" >&2; exit 1; }
ok "mcj --native --no-link all/stw MATCH_JVM"

# 4. OopAndLambdaTest multi-TU (stw & none) + stale .o pruning
for gc in stw none; do
    "$MCJ" aot "$WORK/cls" --main test.OopAndLambdaTest --no-link --aot-opt=all --gc="$gc" -O1 \
        --max-classes-per-tu 1 --max-loc-per-tu 0 -o "$WORK/out/oop_${gc}" >/dev/null
    verify_manifest_and_objs "$WORK/out/oop_${gc}/manifest.json" "$gc" main 3
    link_from_manifest "$WORK/out/oop_${gc}/manifest.json" "$WORK/out/oop_${gc}_bin"
    [ "$("$WORK/out/oop_${gc}_bin")" = "$OOP_JVM" ] || { echo "FAIL: oop_${gc} mismatch" >&2; exit 1; }
    ok "OopAndLambdaTest multi-TU --no-link all/${gc} MATCH_JVM"
done

# Re-emit single-TU into the multi-TU dir and confirm stale aot_unit_*.o are pruned
"$MCJ" aot "$WORK/cls" --main test.OopAndLambdaTest --no-link --aot-opt=all --gc=stw -O1 \
    --max-classes-per-tu 64 --max-loc-per-tu 0 -o "$WORK/out/oop_stw" >/dev/null
STALE_CNT="$(find "$WORK/out/oop_stw" -maxdepth 1 -name 'aot_*.o' | wc -l)"
[ "$STALE_CNT" -eq 1 ] || { echo "FAIL: expected 1 .o after prune, found $STALE_CNT" >&2; exit 1; }
ok "stale aot_*.o pruned on TU count shrink"

# 5. --no-main (entry_symbol == mcj_aot_main)
"$MCJ" aot "$WORK/cls" --main test.CoreTest --no-link --no-main --aot-opt=all --gc=stw -O1 -o "$WORK/out/nomain" >/dev/null
verify_manifest_and_objs "$WORK/out/nomain/manifest.json" stw mcj_aot_main 1
cat > "$WORK/src/host_main.cpp" <<'EOF'
extern "C" int mcj_aot_main(int argc, char** argv);
int main(int argc, char** argv) { return mcj_aot_main(argc, argv); }
EOF
"$CLANGXX" ${GCC_DIR_FLAG:+"$GCC_DIR_FLAG"} -O1 -fPIC -c "$WORK/src/host_main.cpp" -o "$WORK/out/host_main.o"
link_from_manifest "$WORK/out/nomain/manifest.json" "$WORK/out/nomain_bin" "$WORK/out/host_main.o"
[ "$("$WORK/out/nomain_bin")" = "$CORE_JVM" ] || { echo "FAIL: --no-main mismatch" >&2; exit 1; }
ok "CoreTest --no-link --no-main MATCH_JVM"

# 6. --native-lib + JNI (both static .a and dynamic System.load .so)
cat > "$WORK/src/NoLinkJniTest.java" <<'EOF'
public class NoLinkJniTest {
    private static native int staticAdd(int a, int b);
    private static native int dynMul(int a, int b);
    public static void main(String[] args) {
        System.load(args[0]);
        System.out.println("JNI_OK " + staticAdd(19, 28) + " " + dynMul(9, 11));
    }
}
EOF
cat > "$WORK/src/jni_static.c" <<'EOF'
#include <stdint.h>
int32_t Java_NoLinkJniTest_staticAdd(void* env, void* cls, int32_t a, int32_t b) {
    (void)env; (void)cls;
    return a + b;
}
EOF
cat > "$WORK/src/jni_dyn.c" <<'EOF'
#include <stdint.h>
int32_t Java_NoLinkJniTest_dynMul(void* env, void* cls, int32_t a, int32_t b) {
    (void)env; (void)cls;
    return a * b;
}
EOF
"$JAVAC_BIN" -d "$WORK/cls" "$WORK/src/NoLinkJniTest.java"
"$CLANG" -O1 -fPIC -c "$WORK/src/jni_static.c" -o "$WORK/out/jni_static.o"
"$AR_TOOL" rcs "$WORK/out/libjni_static.a" "$WORK/out/jni_static.o"
"$CLANG" -O1 -shared -fPIC "$WORK/src/jni_dyn.c" -o "$WORK/out/libjni_dyn.so"
"$MCJ" aot "$WORK/cls" --main NoLinkJniTest --no-link --aot-opt=all --gc=stw -O1 \
    --native-lib "$WORK/out/libjni_static.a" -o "$WORK/out/jni_test" >/dev/null
verify_manifest_and_objs "$WORK/out/jni_test/manifest.json" stw main 1
python3 - "$WORK/out/jni_test/manifest.json" <<'PY'
import json, sys
m = json.load(open(sys.argv[1]))
assert len(m["native_libs"]) == 1 and m["native_libs"][0].endswith("libjni_static.a")
assert "-rdynamic" in m["link_args"], f"expected -rdynamic in link_args: {m['link_args']}"
PY
link_from_manifest "$WORK/out/jni_test/manifest.json" "$WORK/out/jni_bin"
JNI_OUT="$("$WORK/out/jni_bin" "$WORK/out/libjni_dyn.so")"
[ "$JNI_OUT" = "JNI_OK 47 99" ] || { echo "FAIL: JNI output mismatch: $JNI_OUT" >&2; exit 1; }
ok "JNI (--native-lib static .a + System.load .so) --no-link MATCH"

# 7. OpenSSL MessageDigest SHA-256 test
cat > "$WORK/src/NoLinkCryptoTest.java" <<'EOF'
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
public class NoLinkCryptoTest {
    public static void main(String[] args) throws Exception {
        MessageDigest md = MessageDigest.getInstance("SHA-256");
        byte[] d = md.digest("hello mcj no-link".getBytes(StandardCharsets.UTF_8));
        StringBuilder sb = new StringBuilder();
        for (byte b : d) sb.append(String.format("%02x", b & 0xff));
        System.out.println("SHA256 " + sb);
    }
}
EOF
"$JAVAC_BIN" -d "$WORK/cls" "$WORK/src/NoLinkCryptoTest.java"
CRYPTO_JVM="$("$JAVA_BIN" -cp "$WORK/cls" NoLinkCryptoTest)"
"$MCJ" aot "$WORK/cls" --main NoLinkCryptoTest --no-link --aot-opt=all --gc=stw -O1 -o "$WORK/out/crypto" >/dev/null
verify_manifest_and_objs "$WORK/out/crypto/manifest.json" stw main 1
link_from_manifest "$WORK/out/crypto/manifest.json" "$WORK/out/crypto_bin"
CRYPTO_OUT="$("$WORK/out/crypto_bin")"
[ "$CRYPTO_OUT" = "$CRYPTO_JVM" ] || { echo "FAIL: crypto mismatch: $CRYPTO_OUT vs $CRYPTO_JVM" >&2; exit 1; }
ok "OpenSSL MessageDigest SHA-256 --no-link MATCH_JVM"

# 8. Default -o omitted, path with spaces, and --no-obj-cache
mkdir -p "$WORK/defout"
(cd "$WORK/defout" && "$MCJ" aot "$WORK/cls" --main test.CoreTest --no-link -O1 >/dev/null)
verify_manifest_and_objs "$WORK/defout/mcj_aot_objs/manifest.json" stw main 1
ok "CoreTest --no-link default output (mcj_aot_objs/manifest.json)"

"$MCJ" aot "$WORK/cls" --main test.CoreTest --no-link --no-obj-cache --aot-opt=all --gc=stw -O1 \
    -o "$WORK/out/dir with space/custom.json" >/dev/null
verify_manifest_and_objs "$WORK/out/dir with space/custom.json" stw main 1
link_from_manifest "$WORK/out/dir with space/custom.json" "$WORK/out/dir with space/bin"
[ "$("$WORK/out/dir with space/bin")" = "$CORE_JVM" ] || { echo "FAIL: space path mismatch" >&2; exit 1; }
ok "CoreTest --no-link --no-obj-cache path-with-spaces MATCH_JVM"

# 9. Cache isolation: linked binary and --no-link sharing the exact same MCJ_CACHE_DIR
"$MCJ" aot "$WORK/cls" --main test.CoreTest --aot-opt=all --gc=stw -O1 -o "$WORK/out/linked_1" >/dev/null
[ "$("$WORK/out/linked_1")" = "$CORE_JVM" ] || { echo "FAIL: linked_1 mismatch" >&2; exit 1; }
"$MCJ" aot "$WORK/cls" --main test.CoreTest --no-link --aot-opt=all --gc=stw -O1 -o "$WORK/out/nolink_iso" >/dev/null
verify_manifest_and_objs "$WORK/out/nolink_iso/manifest.json" stw main 1
link_from_manifest "$WORK/out/nolink_iso/manifest.json" "$WORK/out/nolink_iso_bin"
[ "$("$WORK/out/nolink_iso_bin")" = "$CORE_JVM" ] || { echo "FAIL: nolink_iso mismatch" >&2; exit 1; }
"$MCJ" aot "$WORK/cls" --main test.CoreTest --aot-opt=all --gc=stw -O1 -o "$WORK/out/linked_2" >/dev/null
[ "$("$WORK/out/linked_2")" = "$CORE_JVM" ] || { echo "FAIL: linked_2 mismatch" >&2; exit 1; }
ok "Cache isolation between linked and --no-link in shared MCJ_CACHE_DIR"

echo "ALL_NOLINK_TESTS_PASS ($PASS_COUNT checks)"
