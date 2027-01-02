#!/usr/bin/env bash
# End-to-end regression test: direct .dex and multi-DEX .apk inputs in `mcj aot`.
# Tests mcj dex, d8 (--min-api 26 --no-desugaring with invoke-custom), multi-DEX APKs,
# resource embedding vs --no-resources, first-wins shim JAR override, and malformed DEX rejection.
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
if [[ ! -x "$mcj" ]]; then
  echo "mcj binary not found: $mcj" >&2
  exit 1
fi

find_javac() {
  if [[ -n "${JAVA_HOME:-}" && -x "$JAVA_HOME/bin/javac" ]]; then
    echo "$JAVA_HOME/bin/javac"
    return
  fi
  command -v javac 2>/dev/null || true
}

find_d8() {
  if [[ -n "${D8:-}" && -x "$D8" ]]; then
    echo "$D8"
    return
  fi
  local sdk="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}"
  if [[ -n "$sdk" && -d "$sdk/build-tools" ]]; then
    local bt
    bt="$(ls -1 "$sdk/build-tools" | sort -V | tail -n 1)"
    if [[ -n "$bt" && -x "$sdk/build-tools/$bt/d8" ]]; then
      echo "$sdk/build-tools/$bt/d8"
      return
    fi
  fi
  command -v d8 2>/dev/null || true
}

JAVAC=$(find_javac)
if [[ -z "$JAVAC" ]]; then
  echo "javac not found (set JAVA_HOME)" >&2
  exit 1
fi
JAVA="$(dirname "$JAVAC")/java"
JAR="$(dirname "$JAVAC")/jar"
D8_BIN=$(find_d8 || true)

t=$(mktemp -d "${TMPDIR:-/tmp}/mcj-aot-dex.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export MCJ_CACHE_DIR="$t/cache"

echo "[1/8] Compiling fixtures with javac..."
mkdir -p "$t/core_cls" "$t/fix_cls"
"$JAVAC" --release 17 -g -d "$t/core_cls" \
  "$root/tests/fixtures/CoreTest.java" \
  "$root/tests/fixtures/OopAndLambdaTest.java"
"$JAVAC" --release 17 -g -Xlint:all -Werror -d "$t/fix_cls" \
  "$root/tests/dex/DexAotFixture.java"

"$JAR" cf "$t/core.jar" -C "$t/core_cls" .
"$JAR" cf "$t/fixture.jar" -C "$t/fix_cls" .

# JVM baselines
"$JAVA" -cp "$t/core_cls" test.CoreTest > "$t/jvm_core.out"
"$JAVA" -cp "$t/core_cls" test.OopAndLambdaTest > "$t/jvm_oop.out"
"$JAVA" -cp "$t/fix_cls" DexAotFixture > "$t/jvm_fix.out"
"$JAVA" -cp "$t/fix_cls" DexAotFixture no-line no-defaults > "$t/jvm_fix_mcjdex.out"

# JAR AOT baseline for DexAotFixture
"$mcj" aot "$t/fixture.jar" --main DexAotFixture -O1 -o "$t/aot_fix_jar"
"$t/aot_fix_jar" > "$t/aot_fix_jar.out"
diff -u "$t/jvm_fix.out" "$t/aot_fix_jar.out"
echo "  JAR AOT baseline matches JVM (incl. line number & annotations)."

echo "[2/8] Testing mcj dex -> mcj aot round-trips..."
"$mcj" dex "$t/core_cls" -o "$t/core_mcj.dex"
"$mcj" dex "$t/fix_cls" -o "$t/fix_mcj.dex"

"$mcj" aot "$t/core_mcj.dex" --main test.CoreTest -O1 -o "$t/aot_core_mcj"
"$t/aot_core_mcj" > "$t/aot_core_mcj.out"
diff -u "$t/jvm_core.out" "$t/aot_core_mcj.out"

"$mcj" aot "$t/core_mcj.dex" --main test.OopAndLambdaTest -O1 -o "$t/aot_oop_mcj"
"$t/aot_oop_mcj" > "$t/aot_oop_mcj.out"
diff -u "$t/jvm_oop.out" "$t/aot_oop_mcj.out"

"$mcj" aot "$t/fix_mcj.dex" --main DexAotFixture -O1 -o "$t/aot_fix_mcj"
"$t/aot_fix_mcj" no-line no-defaults > "$t/aot_fix_mcj.out"
diff -u "$t/jvm_fix_mcjdex.out" "$t/aot_fix_mcj.out"
echo "  mcj dex -> mcj aot: CoreTest, OopAndLambdaTest, DexAotFixture PASS."

echo "[3/8] Testing d8 (--min-api 26 --no-desugaring, invoke-custom & debug_info) -> mcj aot..."
if [[ -n "$D8_BIN" ]]; then
  mkdir -p "$t/d8_core" "$t/d8_fix"
  "$D8_BIN" --min-api 26 --no-desugaring --output "$t/d8_core" "$t/core.jar"
  "$D8_BIN" --min-api 26 --no-desugaring --output "$t/d8_fix" "$t/fixture.jar"

  "$mcj" aot "$t/d8_core/classes.dex" --main test.CoreTest -O1 -o "$t/aot_core_d8"
  "$t/aot_core_d8" > "$t/aot_core_d8.out"
  diff -u "$t/jvm_core.out" "$t/aot_core_d8.out"

  "$mcj" aot "$t/d8_core/classes.dex" --main test.OopAndLambdaTest -O1 -o "$t/aot_oop_d8"
  "$t/aot_oop_d8" > "$t/aot_oop_d8.out"
  diff -u "$t/jvm_oop.out" "$t/aot_oop_d8.out"

  "$mcj" aot "$t/d8_fix/classes.dex" --main DexAotFixture -O1 -o "$t/aot_fix_d8"
  "$t/aot_fix_d8" > "$t/aot_fix_d8.out"
  diff -u "$t/jvm_fix.out" "$t/aot_fix_d8.out"
  diff -u "$t/aot_fix_jar.out" "$t/aot_fix_d8.out"

  # Also test --gc=none -O2 (with line numbers) and --aot-opt=all (unwind-frames) on DEX input
  "$mcj" aot "$t/d8_fix/classes.dex" --main DexAotFixture --gc=none -O2 -o "$t/aot_fix_d8_nogc"
  "$t/aot_fix_d8_nogc" > "$t/aot_fix_d8_nogc.out"
  diff -u "$t/jvm_fix.out" "$t/aot_fix_d8_nogc.out"

  "$mcj" aot "$t/d8_fix/classes.dex" --main DexAotFixture --aot-opt=all -O2 -o "$t/aot_fix_d8_optall"
  "$t/aot_fix_d8_optall" no-line > "$t/aot_fix_d8_optall.out"
  "$JAVA" -cp "$t/fix_cls" DexAotFixture no-line > "$t/jvm_fix_noline.out"
  diff -u "$t/jvm_fix_noline.out" "$t/aot_fix_d8_optall.out"

  # Also test standard d8 --min-api 26 (desugared lambdas + debug_info)
  mkdir -p "$t/d8_fix_std"
  "$D8_BIN" --min-api 26 --output "$t/d8_fix_std" "$t/fixture.jar"
  "$mcj" aot "$t/d8_fix_std/classes.dex" --main DexAotFixture -O1 -o "$t/aot_fix_d8_std"
  "$t/aot_fix_d8_std" > "$t/aot_fix_d8_std.out"
  diff -u "$t/jvm_fix.out" "$t/aot_fix_d8_std.out"
  echo "  d8 (invoke-custom + desugared + line numbers) -> mcj aot PASS."
else
  echo "  d8 not found; skipping d8 round-trip."
fi

echo "[4/8] Testing multi-DEX .apk (classes.dex + classes2.dex + classes10.dex), resources & --no-resources..."
mkdir -p "$t/mdex/c1" "$t/mdex/c2" "$t/mdex/c10" "$t/mdex/shim"
cat > "$t/mdex/Helper2.java" <<'JAVA'
public class Helper2 {
    public static String tag() { return "from-classes2"; }
}
JAVA
cat > "$t/mdex/Helper10.java" <<'JAVA'
public class Helper10 {
    public static String tag() { return "from-classes10"; }
}
JAVA
cat > "$t/mdex/DupOrder.java" <<'JAVA'
public class DupOrder {
    public static String who() { return "dex2-wins-over-dex10"; }
}
JAVA
cat > "$t/mdex/DupOrderLate.java" <<'JAVA'
// Compiled separately into classes10.dex with same class name to prove numerical sort (2 < 10)
JAVA
cat > "$t/mdex/ShimTarget.java" <<'JAVA'
public class ShimTarget {
    public static String origin() { return "from-apk"; }
}
JAVA
cat > "$t/mdex/MultiDexMain.java" <<'JAVA'
import java.io.InputStream;
public class MultiDexMain {
    static String readRes(String path) throws Exception {
        InputStream in = MultiDexMain.class.getClassLoader().getResourceAsStream(path);
        if (in == null) return "MISSING";
        byte[] buf = new byte[64];
        int n = in.read(buf);
        in.close();
        return new String(buf, 0, n, "UTF-8").trim();
    }
    public static void main(String[] args) throws Exception {
        System.out.println(Helper2.tag() + "|" + Helper10.tag() + "|" +
                           DupOrder.who() + "|" + ShimTarget.origin() + "|" +
                           readRes("assets/hello.txt") + "|" +
                           readRes("META-INF/CERT.RSA"));
    }
}
JAVA

"$JAVAC" --release 17 -d "$t/mdex/c2" "$t/mdex/Helper2.java" "$t/mdex/DupOrder.java"
"$JAVAC" --release 17 -d "$t/mdex/c10" "$t/mdex/Helper10.java"
cat > "$t/mdex/DupOrder.java" <<'JAVA'
public class DupOrder {
    public static String who() { return "WRONG-dex10-won"; }
}
JAVA
"$JAVAC" --release 17 -d "$t/mdex/c10" "$t/mdex/DupOrder.java"
"$JAVAC" --release 17 -cp "$t/mdex/c2:$t/mdex/c10" -d "$t/mdex/c1" "$t/mdex/ShimTarget.java" "$t/mdex/MultiDexMain.java"

# Create shim JAR overriding ShimTarget
cat > "$t/mdex/ShimTarget.java" <<'JAVA'
public class ShimTarget {
    public static String origin() { return "from-shim-jar"; }
}
JAVA
"$JAVAC" --release 17 -d "$t/mdex/shim" "$t/mdex/ShimTarget.java"
"$JAR" cf "$t/shim.jar" -C "$t/mdex/shim" .

"$mcj" dex "$t/mdex/c1" -o "$t/mdex/classes.dex"
"$mcj" dex "$t/mdex/c2" -o "$t/mdex/classes2.dex"
"$mcj" dex "$t/mdex/c10" -o "$t/mdex/classes10.dex"

# Assemble multi-DEX APK (intentionally placing classes10.dex before classes2.dex in ZIP!)
python3 - "$t/multi.apk" "$t/mdex/classes.dex" "$t/mdex/classes10.dex" "$t/mdex/classes2.dex" <<'PY'
import sys, zipfile
apk, d1, d10, d2 = sys.argv[1:5]
with zipfile.ZipFile(apk, "w", compression=zipfile.ZIP_DEFLATED) as z:
    z.write(d1, "classes.dex")
    z.write(d10, "classes10.dex")
    z.write(d2, "classes2.dex")
    z.writestr("AndroidManifest.xml", b"dummy-manifest")
    z.writestr("resources.arsc", b"dummy-arsc")
    z.writestr("assets/hello.txt", b"hello-from-apk\n")
    z.writestr("res/raw/sample.txt", b"raw-res")
    z.writestr("META-INF/CERT.RSA", b"fake-signature")
PY

"$mcj" aot "$t/multi.apk" --main MultiDexMain -O1 -o "$t/aot_multi_res"
got_res=$("$t/aot_multi_res")
[[ "$got_res" == "from-classes2|from-classes10|dex2-wins-over-dex10|from-apk|hello-from-apk|MISSING" ]] || {
  echo "Unexpected multi-DEX APK (default) output: $got_res" >&2; exit 1;
}

"$mcj" aot "$t/multi.apk" --no-resources --main MultiDexMain -O1 -o "$t/aot_multi_nores"
got_nores=$("$t/aot_multi_nores")
[[ "$got_nores" == "from-classes2|from-classes10|dex2-wins-over-dex10|from-apk|MISSING|MISSING" ]] || {
  echo "Unexpected multi-DEX APK (--no-resources) output: $got_nores" >&2; exit 1;
}

echo "[5/8] Testing first-wins deduplication (shim.jar + multi.apk)..."
"$mcj" aot "$t/shim.jar" "$t/multi.apk" --main MultiDexMain -O1 -o "$t/aot_multi_shim"
got_shim=$("$t/aot_multi_shim")
[[ "$got_shim" == "from-classes2|from-classes10|dex2-wins-over-dex10|from-shim-jar|hello-from-apk|MISSING" ]] || {
  echo "Unexpected shim+APK output: $got_shim" >&2; exit 1;
}
echo "  Multi-DEX numerical ordering, resource embedding, --no-resources, and shim override PASS."

echo "[6/8] Testing DexAotFixture packaged inside an APK (with and without --no-resources)..."
if [[ -n "$D8_BIN" ]]; then
  python3 - "$t/fixture.apk" "$t/d8_fix/classes.dex" <<'PY'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1], "w") as z:
    z.write(sys.argv[2], "classes.dex")
    z.writestr("assets/hello.txt", b"apk-asset-ok\n")
PY
  "$mcj" aot "$t/fixture.apk" --main DexAotFixture -O1 -o "$t/aot_fix_apk"
  "$t/aot_fix_apk" check-res > "$t/aot_fix_apk.out"
  { cat "$t/jvm_fix.out"; echo "RES=apk-asset-ok"; } > "$t/exp_fix_apk.out"
  diff -u "$t/exp_fix_apk.out" "$t/aot_fix_apk.out"

  "$mcj" aot "$t/fixture.apk" --no-resources --main DexAotFixture -O1 -o "$t/aot_fix_apk_nores"
  "$t/aot_fix_apk_nores" check-res > "$t/aot_fix_apk_nores.out"
  { cat "$t/jvm_fix.out"; echo "RES=NO_RES"; } > "$t/exp_fix_apk_nores.out"
  diff -u "$t/exp_fix_apk_nores.out" "$t/aot_fix_apk_nores.out"
  echo "  DexAotFixture APK (default & --no-resources) PASS."
fi

echo "[7/8] Testing malformed / truncated DEX & APK negative cases..."
expect_fail() {
  local label="$1"; shift
  if "$mcj" aot "$@" --emit-llvm -o "$t/bad.ll" >"$t/bad.out" 2>&1; then
    echo "FAIL: malformed case '$label' unexpectedly succeeded!" >&2
    exit 1
  fi
}

: > "$t/empty.dex"
printf 'notadex!' > "$t/badmagic.dex"
printf 'dex\n034\0' > "$t/oldver.dex"
head -c 64 "$t/fix_mcj.dex" > "$t/trunc_hdr.dex"
head -c $(( $(wc -c < "$t/fix_mcj.dex") / 2 )) "$t/fix_mcj.dex" > "$t/trunc_body.dex"
python3 - "$t/fix_mcj.dex" "$t/bad_endian.dex" "$t/bad_str_off.dex" "$t/corrupt.apk" <<'PY'
import sys, struct, zipfile
data = bytearray(open(sys.argv[1], "rb").read())
be = bytearray(data)
struct.pack_into("<I", be, 40, 0x78563412)
open(sys.argv[2], "wb").write(be)
bs = bytearray(data)
struct.pack_into("<I", bs, 60, 0x7FFFFFF0)
open(sys.argv[3], "wb").write(bs)
with zipfile.ZipFile(sys.argv[4], "w") as z:
    z.writestr("classes.dex", data[:len(data)//2])
PY

expect_fail "empty.dex" "$t/empty.dex"
expect_fail "badmagic.dex" "$t/badmagic.dex"
expect_fail "oldver.dex" "$t/oldver.dex"
expect_fail "trunc_hdr.dex" "$t/trunc_hdr.dex"
expect_fail "trunc_body.dex" "$t/trunc_body.dex"
expect_fail "bad_endian.dex" "$t/bad_endian.dex"
expect_fail "bad_str_off.dex" "$t/bad_str_off.dex"
expect_fail "corrupt.apk" "$t/corrupt.apk"
echo "  All 8 malformed/truncated DEX/APK cases rejected cleanly."

echo "[8/8] Testing >32 KB widened conditional branches & edge-case DEX rejection..."
mkdir -p "$t/wide_cls"
python3 - "$t/WideBranchTest.java" <<'PY'
import sys

def pad_body(var, count, seed):
    # Each line lowers to ~22 JVM bytes (mcj dex) and stays well inside Dalvik's
    # 16-bit code-unit branch range, so 2000 lines yields ~44 KB JVM bytecode (<65535).
    lines = []
    for k in range(1, count + 1):
        c1 = ((k * 131 + seed * 17) & 0x7FFF) + 1000
        c2 = ((k * 257 + seed * 31) & 0x7FFF) + 2000
        lines.append(f"            {var} = ({var} + {c1}) ^ {c2};")
    return "\n".join(lines)

src = f"""public class WideBranchTest {{
    // Exercises >32 KB ifeq/ifne with fallthrough edge materialization (Zero32 -> Int loop header)
    static int wideEq(int x, int n) {{
        int acc = 0;
        if (x == 0) {{
            for (int i = 0; i < n; i++) {{
                acc += i * 3 + 1;
            }}
{pad_body("acc", 2000, 1)}
            return acc;
        }}
        return acc + x + 7;
    }}

    // Exercises >32 KB if_acmpeq/if_acmpne and ifnull/ifnonnull
    static int wideRef(Object a, Object b, int seed) {{
        int s = seed;
        int z = 0;
        if (a == b) {{
            for (int i = 0; i < 4; i++) {{
                z += s + i;
            }}
{pad_body("z", 2000, 2)}
            return z;
        }}
        return -seed - 11;
    }}

    static int wideNull(Object a, int seed) {{
        int s = 0;
        if (a != null) {{
            for (int i = 0; i < 3; i++) {{
                s += seed + i;
            }}
{pad_body("s", 2000, 3)}
            return s;
        }}
        return 42;
    }}

    static int wideCmp(int a, int b) {{
        int s = 0;
        if (a < b) {{
            for (int i = 0; i < 2; i++) {{
                s += a + b + i;
            }}
{pad_body("s", 2000, 4)}
            return s;
        }}
        return a - b;
    }}

    static int switchMaxInt(int x) {{
        switch (x) {{
            case Integer.MAX_VALUE: return 111;
            default: return -1;
        }}
    }}

    public static void main(String[] args) {{
        Object o1 = new Object();
        Object o2 = new Object();
        System.out.println(wideEq(0, 5) + "|" + wideEq(9, 5) + "|" +
                           wideRef(o1, o1, 3) + "|" + wideRef(o1, o2, 3) + "|" +
                           wideNull(o1, 5) + "|" + wideNull(null, 5) + "|" +
                           wideCmp(2, 5) + "|" + wideCmp(5, 2) + "|" +
                           switchMaxInt(Integer.MAX_VALUE) + "|" + switchMaxInt(0));
    }}
}}
"""
open(sys.argv[1], "w").write(src)
PY
"$JAVAC" --release 17 -d "$t/wide_cls" "$t/WideBranchTest.java"
"$JAVA" -cp "$t/wide_cls" WideBranchTest > "$t/jvm_wide.out"

# Test both mcj dex and d8 (if available) -> mcj aot for >32 KB widened conditional branches
"$mcj" dex "$t/wide_cls" -o "$t/wide_mcj.dex"
"$mcj" aot "$t/wide_mcj.dex" --main WideBranchTest -O1 -o "$t/aot_wide_mcj"
"$t/aot_wide_mcj" > "$t/aot_wide_mcj.out"
diff -u "$t/jvm_wide.out" "$t/aot_wide_mcj.out"

if [[ -n "$D8_BIN" ]]; then
  "$JAR" cf "$t/wide.jar" -C "$t/wide_cls" .
  mkdir -p "$t/d8_wide"
  "$D8_BIN" --min-api 26 --no-desugaring --output "$t/d8_wide" "$t/wide.jar"
  "$mcj" aot "$t/d8_wide/classes.dex" --main WideBranchTest -O1 -o "$t/aot_wide_d8"
  "$t/aot_wide_d8" > "$t/aot_wide_d8.out"
  diff -u "$t/jvm_wide.out" "$t/aot_wide_d8.out"
fi

# Additional targeted malformed-DEX regression cases (deep array type, mismatched static_values,
# branch targeting move-exception, filled-new-array with wide [J element, and payload-only code_item)
python3 - "$t/bad_deep_arr.dex" "$t/bad_static_val.dex" "$t/bad_move_exc.dex" "$t/bad_fna_wide.dex" "$t/bad_payload_only.dex" <<'PY'
import struct, sys

def uleb(v):
    out = bytearray()
    while True:
        b = v & 0x7F
        v >>= 7
        if v:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)

def build_min_dex(strings, types, protos=(), fields=(), methods=(),
                  class_defs=(), extra_blobs=()):
    # extra_blobs: list of bytes placed in data section; returns list of offsets
    hdr_sz = 0x70
    str_off = hdr_sz if strings else 0
    typ_off = str_off + len(strings) * 4 if types else 0
    pro_off = (str_off + len(strings) * 4 + len(types) * 4) if protos else 0
    fld_off = (hdr_sz + len(strings) * 4 + len(types) * 4 + len(protos) * 12) if fields else 0
    mth_off = (hdr_sz + len(strings) * 4 + len(types) * 4 + len(protos) * 12 + len(fields) * 8) if methods else 0
    cls_off = (hdr_sz + len(strings) * 4 + len(types) * 4 + len(protos) * 12 + len(fields) * 8 + len(methods) * 8) if class_defs else 0
    data_start = hdr_sz + len(strings) * 4 + len(types) * 4 + len(protos) * 12 + len(fields) * 8 + len(methods) * 8 + len(class_defs) * 32
    data_buf = bytearray()
    def align4():
        while len(data_buf) & 3:
            data_buf.append(0)
    str_data_offs = []
    for s in strings:
        str_data_offs.append(data_start + len(data_buf))
        data_buf += uleb(len(s)) + s.encode("ascii") + b"\x00"
    blob_offs = []
    for bl in extra_blobs:
        align4()
        blob_offs.append(data_start + len(data_buf))
        data_buf += bl
    file_sz = data_start + len(data_buf)
    hdr = bytearray(hdr_sz)
    hdr[0:8] = b"dex\n035\x00"
    struct.pack_into("<III", hdr, 32, file_sz, hdr_sz, 0x12345678)
    struct.pack_into("<IIIIIIIIIIIIII", hdr, 56,
                     len(strings), str_off,
                     len(types), typ_off,
                     len(protos), pro_off,
                     len(fields), fld_off,
                     len(methods), mth_off,
                     len(class_defs), cls_off,
                     len(data_buf), data_start)
    body = bytearray()
    for o in str_data_offs: body += struct.pack("<I", o)
    for ti in types: body += struct.pack("<I", ti)
    for s, r, p in protos: body += struct.pack("<III", s, r, p)
    for c, t, n in fields: body += struct.pack("<HHI", c, t, n)
    for c, p, n in methods: body += struct.pack("<HHI", c, p, n)
    for cd in class_defs:
        # cd fields: (cidx, acc, sidx, ioff, sfoff, aoff, cdoff_fn, svoff_fn)
        cidx, acc, sidx, cdo, svo = cd
        body += struct.pack("<IIIIIIII", cidx, acc, sidx, 0, 0xFFFFFFFF, 0,
                            blob_offs[cdo] if cdo is not None else 0,
                            blob_offs[svo] if svo is not None else 0)
    return bytes(hdr) + bytes(body) + bytes(data_buf)

# 1. >255 leading '[' array descriptor
open(sys.argv[1], "wb").write(build_min_dex(["[" * 260 + "I"], [0]))

# 2. Mismatched static_values_off (kValInt = 0x04 on Ljava/lang/String;)
cd_sv = uleb(1) + uleb(0) + uleb(0) + uleb(0) + uleb(0) + uleb(0x19) # 1 public static final field
sv_arr = uleb(1) + bytes([0x04, 0x2A]) # int 42
open(sys.argv[2], "wb").write(build_min_dex(
    ["LA;", "Ljava/lang/Object;", "Ljava/lang/String;", "S"],
    [0, 1, 2],
    fields=[(0, 2, 3)],
    class_defs=[(0, 1, 1, 0, 1)],
    extra_blobs=[cd_sv, sv_arr],
))

# 3. Branch targeting move-exception (goto +1; move-exception v0; return-void)
code_me = struct.pack("<HHHHIIHHH", 1, 0, 0, 0, 0, 3, 0x0128, 0x000D, 0x000E)
# patch class_data_item with actual code offset by placing code at blob 0
# first pass to compute data_start + aligned offset of blob 0:
# hdr(112) + 5*4 + 2*4 + 1*12 + 1*8 + 1*32 = 192
str_lens = sum(1 + len(s) + 1 for s in ["LA;", "Ljava/lang/Object;", "V", "m"])
code_off = (112 + 4*4 + 3*4 + 1*12 + 1*8 + 1*32) + str_lens
code_off = (code_off + 3) & ~3
cd_me = uleb(0) + uleb(0) + uleb(1) + uleb(0) + uleb(0) + uleb(0x09) + uleb(code_off)
open(sys.argv[3], "wb").write(build_min_dex(
    ["LA;", "Ljava/lang/Object;", "V", "m"],
    [0, 1, 2],
    protos=[(2, 2, 0)],
    methods=[(0, 0, 3)],
    class_defs=[(0, 1, 1, 1, None)],
    extra_blobs=[code_me, cd_me],
))

# 4. filled-new-array with wide [J element descriptor
code_fna = struct.pack("<HHHHIIHHHH", 2, 0, 0, 0, 0, 4, 0x1024, 3, 0x0000, 0x000E)
str_lens4 = sum(1 + len(s) + 1 for s in ["LA;", "Ljava/lang/Object;", "V", "[J", "m"])
code_off4 = (112 + 5*4 + 4*4 + 1*12 + 1*8 + 1*32) + str_lens4
code_off4 = (code_off4 + 3) & ~3
cd_fna = uleb(0) + uleb(0) + uleb(1) + uleb(0) + uleb(0) + uleb(0x09) + uleb(code_off4)
open(sys.argv[4], "wb").write(build_min_dex(
    ["LA;", "Ljava/lang/Object;", "V", "[J", "m"],
    [0, 1, 2, 3],
    protos=[(2, 2, 0)],
    methods=[(0, 0, 4)],
    class_defs=[(0, 1, 1, 1, None)],
    extra_blobs=[code_fna, cd_fna],
))

# 5. Payload-only code_item (insns_size=2 containing only an empty sparse-switch payload 0x0200, 0x0000)
code_po = struct.pack("<HHHHIIHH", 1, 0, 0, 0, 0, 2, 0x0200, 0x0000)
cd_po = uleb(0) + uleb(0) + uleb(1) + uleb(0) + uleb(0) + uleb(0x09) + uleb(code_off)
open(sys.argv[5], "wb").write(build_min_dex(
    ["LA;", "Ljava/lang/Object;", "V", "m"],
    [0, 1, 2],
    protos=[(2, 2, 0)],
    methods=[(0, 0, 3)],
    class_defs=[(0, 1, 1, 1, None)],
    extra_blobs=[code_po, cd_po],
))
PY
expect_fail_msg() {
  local label="$1" needle="$2"; shift 2
  if "$mcj" aot "$@" --emit-llvm -o "$t/bad.ll" >"$t/bad.out" 2>&1; then
    echo "FAIL: malformed case '$label' unexpectedly succeeded!" >&2
    exit 1
  fi
  if ! grep -Fq "$needle" "$t/bad.out"; then
    echo "FAIL: malformed case '$label' did not mention '$needle':" >&2
    cat "$t/bad.out" >&2
    exit 1
  fi
}
expect_fail_msg "bad_deep_arr.dex" "255 array dimensions" "$t/bad_deep_arr.dex"
expect_fail_msg "bad_static_val.dex" "incompatible static_values_off" "$t/bad_static_val.dex"
expect_fail_msg "bad_move_exc.dex" "targets move-exception" "$t/bad_move_exc.dex"
expect_fail_msg "bad_fna_wide.dex" "wide or void element type" "$t/bad_fna_wide.dex"
expect_fail_msg "bad_payload_only.dex" "no executable instructions" "$t/bad_payload_only.dex"
echo "  >32 KB widened conditional branches & targeted malformed-DEX checks PASS."

echo "AOT_DEX_TEST_PASS"
