#!/usr/bin/env bash
set -euo pipefail
unset _JAVA_OPTIONS

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
MCJ_BIN="${MCJ_BIN:-$ROOT_DIR/build/mcj}"
MCJ_NOS_BIN="${MCJ_NOS_BIN:-$ROOT_DIR/build/mcj-nos}"

if [[ ! -x "$MCJ_BIN" ]]; then
    echo "FAIL: mcj binary not found at $MCJ_BIN" >&2
    exit 1
fi

JAVAC_BIN="${JAVA_HOME:+$JAVA_HOME/bin/javac}"
JAVA_BIN="${JAVA_HOME:+$JAVA_HOME/bin/java}"
if [[ -z "${JAVAC_BIN:-}" || ! -x "$JAVAC_BIN" ]]; then
    JAVAC_BIN="$(command -v javac)"
fi
if [[ -z "${JAVA_BIN:-}" || ! -x "$JAVA_BIN" ]]; then
    JAVA_BIN="$(command -v java)"
fi

WORK="$(mktemp -d /tmp/mcj-sidx-test.XXXXXX)"
POOL_DIR=""
cleanup() {
    if [[ -n "$POOL_DIR" && -x "$MCJ_NOS_BIN" ]]; then
        "$MCJ_NOS_BIN" pool --shutdown "$POOL_DIR" >/dev/null 2>&1 || true
    fi
    rm -rf "$WORK"
}
trap cleanup EXIT

export MCJ_CACHE_DIR="$WORK/cache"
mkdir -p "$MCJ_CACHE_DIR" "$WORK/jars" "$WORK/src" "$WORK/libsrc" "$WORK/libcls"

echo "=== FR-64 Super-Index & Persistent Worker Test Suite ==="

# 1. Build real executable library classes with javac for runtime verification
cat > "$WORK/libsrc/Iface.java" <<'EOF'
package demo;
public interface Iface {
    int IFACE_K = 7;
    int compute(int x);
}
EOF

cat > "$WORK/libsrc/Base.java" <<'EOF'
package demo;
public class Base {
    public static final int BASE_INT = 42;
    public static final float BASE_NEG_ZERO = -0.0f;
    public static final double BASE_PI = 3.141592653589793;
    public static final String BASE_TAG = "base-tag";
    public int baseVal() { return BASE_INT; }
}
EOF

cat > "$WORK/libsrc/Sub.java" <<'EOF'
package demo;
public class Sub extends Base implements Iface {
    public int compute(int x) { return x * IFACE_K + baseVal(); }
    public static int subMul(int x) { return x * 3; }
}
EOF

cat > "$WORK/libsrc/Outer.java" <<'EOF'
package demo;
public class Outer {
    public static class Inner {
        public static int tag() { return 99; }
    }
}
EOF

cat > "$WORK/libsrc/WildA.java" <<'EOF'
package pkg500;
public class WildA {
    public static int a() { return 501; }
}
EOF

cat > "$WORK/libsrc/WildB.java" <<'EOF'
package pkg500;
public class WildB {
    public static int b() { return 502; }
}
EOF

cat > "$WORK/libsrc/TailLib.java" <<'EOF'
package pkg999;
public class TailLib {
    public static final int TAIL_CONST = 999;
    public static int tail() { return TAIL_CONST; }
}
EOF

cat > "$WORK/libsrc/Added.java" <<'EOF'
package extra;
public class Added {
    public static final int ADDED_CONST = 777;
    public static int ok() { return ADDED_CONST; }
}
EOF

"$JAVAC_BIN" -source 17 -target 17 -d "$WORK/libcls" \
    "$WORK/libsrc/Iface.java" "$WORK/libsrc/Base.java" "$WORK/libsrc/Sub.java" \
    "$WORK/libsrc/Outer.java" "$WORK/libsrc/WildA.java" "$WORK/libsrc/WildB.java" \
    "$WORK/libsrc/TailLib.java" "$WORK/libsrc/Added.java"

make_dup_class() {
    local val="$1"
    local out_dir="$2"
    mkdir -p "$out_dir"
    cat > "$out_dir/Dup.java" <<EOF
package demo;
public class Dup {
    public static final int WINNER = $val;
    public static int get() { return WINNER; }
}
EOF
    "$JAVAC_BIN" -source 17 -target 17 -d "$out_dir" "$out_dir/Dup.java"
}

make_dup_class 111 "$WORK/dup111"
make_dup_class 222 "$WORK/dup222"
make_dup_class 333 "$WORK/dup333"
make_dup_class 444 "$WORK/dup444"

# 2. Generate 1,000 JARs containing 100,000+ valid .class files in Python
python3 - "$WORK" <<'PY'
import os, struct, sys, time, zipfile

work = sys.argv[1]
jars_dir = os.path.join(work, "jars")
libcls = os.path.join(work, "libcls")

def build_min_class(internal_name: str, const_val: int) -> bytes:
    # Valid classfile v49.0: public class <internal_name> extends java/lang/Object {
    #   public static final int ID = const_val;
    # }
    n_bytes = internal_name.encode("utf-8")
    obj_bytes = b"java/lang/Object"
    f_name = b"ID"
    f_desc = b"I"
    cv_attr = b"ConstantValue"

    # Constant pool entries (1..9):
    # 1: Utf8 internal_name
    # 2: Class #1
    # 3: Utf8 java/lang/Object
    # 4: Class #3
    # 5: Utf8 ID
    # 6: Utf8 I
    # 7: Utf8 ConstantValue
    # 8: Integer const_val
    out = bytearray()
    out += struct.pack(">IHHH", 0xCAFEBABE, 0, 49, 9)
    out += b"\x01" + struct.pack(">H", len(n_bytes)) + n_bytes
    out += b"\x07" + struct.pack(">H", 1)
    out += b"\x01" + struct.pack(">H", len(obj_bytes)) + obj_bytes
    out += b"\x07" + struct.pack(">H", 3)
    out += b"\x01" + struct.pack(">H", len(f_name)) + f_name
    out += b"\x01" + struct.pack(">H", len(f_desc)) + f_desc
    out += b"\x01" + struct.pack(">H", len(cv_attr)) + cv_attr
    out += b"\x03" + struct.pack(">i", const_val)
    # access_flags=PUBLIC|SUPER, this=#2, super=#4, interfaces=0, fields=1
    out += struct.pack(">HHHHH", 0x0021, 2, 4, 0, 1)
    # field: PUBLIC|STATIC|FINAL, name=#5, desc=#6, attrs=1 (ConstantValue #8)
    out += struct.pack(">HHHHHIH", 0x0019, 5, 6, 1, 7, 2, 8)
    # methods=0, class attrs=0
    out += struct.pack(">HH", 0, 0)
    return bytes(out)

t0 = time.monotonic()
num_jars = 1000
classes_per_jar = 100
jar_paths = []
total_classes = 0

for j in range(num_jars):
    jpath = os.path.join(jars_dir, f"lib_{j:04d}.jar")
    jar_paths.append(jpath)
    pkg = f"pkg{j:03d}"
    with zipfile.ZipFile(jpath, "w", compression=zipfile.ZIP_STORED) as zf:
        for c in range(classes_per_jar):
            cname = f"{pkg}/C{c:02d}"
            zf.writestr(cname + ".class", build_min_class(cname, j * 100 + c))
            total_classes += 1
        if j == 0:
            for rel in ("demo/Iface.class", "demo/Base.class", "demo/Sub.class",
                        "demo/Outer.class", "demo/Outer$Inner.class"):
                zf.write(os.path.join(libcls, rel), rel)
                total_classes += 1
            zf.write(os.path.join(work, "dup111/demo/Dup.class"), "demo/Dup.class")
            total_classes += 1
        elif j == 1:
            zf.write(os.path.join(work, "dup222/demo/Dup.class"), "demo/Dup.class")
            total_classes += 1
        elif j == 500:
            for rel in ("pkg500/WildA.class", "pkg500/WildB.class"):
                zf.write(os.path.join(libcls, rel), rel)
                total_classes += 1
        elif j == 999:
            zf.write(os.path.join(libcls, "pkg999/TailLib.class"), "pkg999/TailLib.class")
            total_classes += 1

# Extra jar for add/remove invalidation test
extra_jar = os.path.join(work, "extra.jar")
with zipfile.ZipFile(extra_jar, "w", compression=zipfile.ZIP_STORED) as zf:
    zf.write(os.path.join(libcls, "extra/Added.class"), "extra/Added.class")

with open(os.path.join(work, "cp.argfile"), "w") as f:
    f.write("-cp\n" + ":".join(jar_paths) + "\n")

reordered = [jar_paths[1], jar_paths[0]] + jar_paths[2:]
with open(os.path.join(work, "cp_reordered.argfile"), "w") as f:
    f.write("-cp\n" + ":".join(reordered) + "\n")

with open(os.path.join(work, "cp_extra.argfile"), "w") as f:
    f.write("-cp\n" + ":".join(jar_paths + [extra_jar]) + "\n")

with open(os.path.join(work, "cp_removed.argfile"), "w") as f:
    f.write("-cp\n" + ":".join(jar_paths[:-1]) + "\n")

dt = (time.monotonic() - t0) * 1000.0
print(f"Generated {num_jars} JARs with {total_classes} classes in {dt:.1f} ms")
assert total_classes >= 100000
PY

# 3. Write Java test sources
cat > "$WORK/src/App.java" <<'EOF'
import demo.Base;
import demo.Dup;
import demo.Iface;
import demo.Outer;
import demo.Sub;
import pkg500.*;
import pkg999.TailLib;

public class App {
    public static void main(String[] args) {
        Sub s = new Sub();
        Iface iface = s;
        Base b = s;
        int sum = iface.compute(5) + b.baseVal() + Sub.subMul(4)
                + Outer.Inner.tag() + WildA.a() + WildB.b() + TailLib.tail()
                + Dup.WINNER + pkg000.C00.ID + pkg999.C99.ID;
        int negZeroBits = Float.floatToRawIntBits(Base.BASE_NEG_ZERO);
        long piBits = Double.doubleToRawLongBits(Base.BASE_PI);
        System.out.println("sum=" + sum + " win=" + Dup.WINNER + " tag=" + Base.BASE_TAG
                + " nz=" + Integer.toHexString(negZeroBits)
                + " pi=" + Long.toHexString(piBits));
    }
}
EOF

cat > "$WORK/src/App2.java" <<'EOF'
package leakpkg;
import demo.Sub;
import pkg500.*;

public class App2 {
    public static final int SECRET = 4242;
    public static int value() {
        return new Sub().compute(2) + WildA.a() + pkg123.C45.ID;
    }
}
EOF

cat > "$WORK/src/App3.java" <<'EOF'
import demo.Outer;
import pkg999.TailLib;

public class App3 {
    public static int value() {
        return Outer.Inner.tag() + TailLib.tail() + pkg777.C07.ID;
    }
}
EOF

cat > "$WORK/src/AppLeakCheck.java" <<'EOF'
import leakpkg.*;

public class AppLeakCheck {
    public static void main(String[] args) {
        System.out.println("LEAK=" + App2.SECRET);
    }
}
EOF

cat > "$WORK/src/Broken.java" <<'EOF'
public class Broken {
    public static int f() {
        int x = ;
        return x;
    }
}
EOF

cat > "$WORK/src/DupCheck.java" <<'EOF'
import demo.Dup;

public class DupCheck {
    public static void main(String[] args) {
        System.out.println("DUP=" + Dup.WINNER);
    }
}
EOF

cat > "$WORK/src/ExtraUser.java" <<'EOF'
import extra.*;

public class ExtraUser {
    public static void main(String[] args) {
        System.out.println("ADDED=" + Added.ADDED_CONST);
    }
}
EOF

cat > "$WORK/src/TailUser.java" <<'EOF'
import pkg999.*;

public class TailUser {
    public static void main(String[] args) {
        System.out.println("TAIL=" + TailLib.TAIL_CONST);
    }
}
EOF

# 4. Run full verification & benchmark suite in Python for accurate timing & protocol checks
python3 - "$MCJ_BIN" "$MCJ_NOS_BIN" "$JAVA_BIN" "$WORK" <<'PY'
import glob, hashlib, os, re, shutil, statistics, struct, subprocess, sys, time, zipfile

mcj_bin, mcj_nos_bin, java_bin, work = sys.argv[1:5]
cache_dir = os.environ["MCJ_CACHE_DIR"]

def run_timed(cmd, env=None, cwd=None):
    t0 = time.monotonic()
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env, cwd=cwd)
    dt_ms = (time.monotonic() - t0) * 1000.0
    return p.returncode, p.stdout, p.stderr, dt_ms

def dir_sha256(d):
    res = {}
    for root, _, files in os.walk(d):
        for fn in sorted(files):
            full = os.path.join(root, fn)
            rel = os.path.relpath(full, d)
            with open(full, "rb") as f:
                res[rel] = hashlib.sha256(f.read()).hexdigest()
    return res

def parse_dec(stderr):
    m = re.search(r"dec=(\d+)", stderr)
    return int(m.group(1)) if m else None

# --- Test 1: Cold build + Warm super-index + Baseline --no-super-index ---
out_cold = os.path.join(work, "out_cold")
out_warm = os.path.join(work, "out_warm")
out_nosidx = os.path.join(work, "out_nosidx")
cp_arg = "@" + os.path.join(work, "cp.argfile")
app_java = os.path.join(work, "src/App.java")

rc, _, err_cold, cold_ms = run_timed([
    mcj_bin, "--no-android", "--no-java-fallback", "--stats",
    "-d", out_cold, cp_arg, app_java
])
assert rc == 0, f"cold build failed: {err_cold}"
assert "sidx=build" in err_cold, f"expected sidx=build in cold stats: {err_cold}"
dec_cold = parse_dec(err_cold)
assert dec_cold is not None and dec_cold < 500, f"expected lazy decoding (<500), got {dec_cold}: {err_cold}"
sidx_files = glob.glob(os.path.join(cache_dir, "sidx-*.mcjsidx"))
assert len(sidx_files) == 1, f"expected 1 .mcjsidx file, got {sidx_files}"
sidx_size_mb = os.path.getsize(sidx_files[0]) / (1024 * 1024)
print(f"[Test 1] Cold build (1000 JARs / 100k+ cls): wall={cold_ms:.1f} ms, sidx={sidx_size_mb:.2f} MiB, {err_cold.strip()}")

warm_times = []
err_warm = ""
for i in range(3):
    if os.path.exists(out_warm):
        shutil.rmtree(out_warm)
    rc, _, err_warm, ms = run_timed([
        mcj_bin, "--no-android", "--no-java-fallback", "--stats",
        "-d", out_warm, cp_arg, app_java
    ])
    assert rc == 0, f"warm run {i} failed: {err_warm}"
    assert "sidx=hit" in err_warm, f"expected sidx=hit in warm stats: {err_warm}"
    dec_warm = parse_dec(err_warm)
    assert dec_warm is not None and dec_warm < 500, f"expected lazy decoding (<500), got {dec_warm}"
    warm_times.append(ms)

warm_med = statistics.median(warm_times)
print(f"[Test 1] Warm super-index (3 runs): {[round(x, 1) for x in warm_times]} ms (median={warm_med:.1f} ms), {err_warm.strip()}")
assert warm_med < 100.0, f"warm single-file compile exceeded 100 ms budget: {warm_med:.1f} ms"

rc, _, err_nosidx, nosidx_ms = run_timed([
    mcj_bin, "--no-android", "--no-java-fallback", "--no-super-index", "--stats",
    "-d", out_nosidx, cp_arg, app_java
])
assert rc == 0, f"--no-super-index failed: {err_nosidx}"
assert "sidx=" not in err_nosidx, f"did not expect sidx= with --no-super-index: {err_nosidx}"
print(f"[Test 1] Baseline --no-super-index (warm per-JAR .mcjidx): wall={nosidx_ms:.1f} ms (speedup={nosidx_ms / warm_med:.1f}x), {err_nosidx.strip()}")

h_cold = dir_sha256(out_cold)
h_warm = dir_sha256(out_warm)
h_nosidx = dir_sha256(out_nosidx)
assert h_cold == h_warm == h_nosidx and len(h_warm) > 0, f"bytecode mismatch: {h_cold} vs {h_warm} vs {h_nosidx}"

# Runtime verification with java -Xverify:all
run_cp = ":".join([
    out_warm,
    os.path.join(work, "jars/lib_0000.jar"),
    os.path.join(work, "jars/lib_0001.jar"),
    os.path.join(work, "jars/lib_0500.jar"),
    os.path.join(work, "jars/lib_0999.jar"),
])
rc, out_run, err_run, _ = run_timed([java_bin, "-Xverify:all", "-cp", run_cp, "App"])
assert rc == 0, f"java -Xverify:all failed: {err_run}"
expected_sum = (5 * 7 + 42) + 42 + (4 * 3) + 99 + 501 + 502 + 999 + 111 + 0 + 99999
expected_line = f"sum={expected_sum} win=111 tag=base-tag nz=80000000 pi=400921fb54442d18"
assert out_run.strip() == expected_line, f"unexpected stdout: got {out_run.strip()!r}, want {expected_line!r}"
print(f"[Test 1] PASS: byte-identical .class + java -Xverify:all runtime verified ({out_run.strip()})")

# --- Test 2: Classpath precedence (first JAR wins) & reorder invalidation ---
dup_java = os.path.join(work, "src/DupCheck.java")
out_dup1 = os.path.join(work, "out_dup1")
out_dup2 = os.path.join(work, "out_dup2")
cp_reord = "@" + os.path.join(work, "cp_reordered.argfile")

rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--stats", "-d", out_dup1, cp_arg, dup_java])
assert rc == 0 and "sidx=hit" in err, f"dup1 failed: {err}"
rc, out_r, err_r, _ = run_timed([java_bin, "-Xverify:all", "-cp", out_dup1 + ":" + os.path.join(work, "jars/lib_0000.jar"), "DupCheck"])
assert rc == 0 and out_r.strip() == "DUP=111", f"expected DUP=111, got {out_r!r} / {err_r}"

rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--stats", "-d", out_dup2, cp_reord, dup_java])
assert rc == 0 and "sidx=build" in err, f"expected reorder miss sidx=build: {err}"
rc, out_r, err_r, _ = run_timed([java_bin, "-Xverify:all", "-cp", out_dup2 + ":" + os.path.join(work, "jars/lib_0001.jar"), "DupCheck"])
assert rc == 0 and out_r.strip() == "DUP=222", f"expected DUP=222 after reorder, got {out_r!r} / {err_r}"

# Directory before archives must override super-index while keeping sidx=hit
out_dup_dir = os.path.join(work, "out_dup_dir")
rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--stats",
                           "-cp", os.path.join(work, "dup333"), cp_arg, "-d", out_dup_dir, dup_java])
assert rc == 0 and "sidx=hit" in err, f"expected pre-dir override with sidx=hit: {err}"
rc, out_r, err_r, _ = run_timed([java_bin, "-Xverify:all", "-cp", out_dup_dir + ":" + os.path.join(work, "dup333"), "DupCheck"])
assert rc == 0 and out_r.strip() == "DUP=333", f"expected pre-dir DUP=333, got {out_r!r} / {err_r}"
print("[Test 2] PASS: first-JAR-wins precedence, pre-dir override, & reorder invalidation verified")

# --- Test 3: Sub-second JAR edit, add, and remove invalidation ---
def rewrite_jar1_dup(dup_class_path):
    j1 = os.path.join(work, "jars/lib_0001.jar")
    tmp = j1 + ".new"
    with zipfile.ZipFile(j1, "r") as zin, zipfile.ZipFile(tmp, "w", compression=zipfile.ZIP_STORED) as zout:
        for item in zin.infolist():
            if item.filename == "demo/Dup.class":
                continue
            zout.writestr(item, zin.read(item.filename))
        zout.write(dup_class_path, "demo/Dup.class")
    os.replace(tmp, j1)

rewrite_jar1_dup(os.path.join(work, "dup333/demo/Dup.class"))
out_dup3 = os.path.join(work, "out_dup3")
rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--stats", "-d", out_dup3, cp_reord, dup_java])
assert rc == 0 and "sidx=build" in err, f"expected edit miss sidx=build: {err}"
rc, out_r, err_r, _ = run_timed([java_bin, "-Xverify:all", "-cp", out_dup3 + ":" + os.path.join(work, "jars/lib_0001.jar"), "DupCheck"])
assert rc == 0 and out_r.strip() == "DUP=333", f"expected DUP=333 after in-place edit, got {out_r!r} / {err_r}"

extra_java = os.path.join(work, "src/ExtraUser.java")
cp_extra = "@" + os.path.join(work, "cp_extra.argfile")
out_extra = os.path.join(work, "out_extra")
rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--stats", "-d", out_extra, cp_extra, extra_java])
assert rc == 0 and "sidx=build" in err, f"expected add-JAR sidx=build: {err}"
rc, out_r, err_r, _ = run_timed([java_bin, "-Xverify:all", "-cp", out_extra + ":" + os.path.join(work, "extra.jar"), "ExtraUser"])
assert rc == 0 and out_r.strip() == "ADDED=777", f"expected ADDED=777, got {out_r!r} / {err_r}"

# Remove extra.jar -> ExtraUser must NOT resolve extra.Added via wildcard import or inline ADDED_CONST
out_extra_rm = os.path.join(work, "out_extra_rm")
rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--stats", "-d", out_extra_rm, cp_arg, extra_java])
if rc == 0:
    # Even if permissive sema compiles an unresolved reference, it must NOT resolve extra/Added or fold 777
    rc_r, out_r, _, _ = run_timed([java_bin, "-Xverify:all", "-cp", out_extra_rm + ":" + os.path.join(work, "extra.jar"), "ExtraUser"])
    assert rc_r != 0 or out_r.strip() != "ADDED=777", f"extra.Added unexpectedly resolved after extra.jar removal: rc={rc_r} out={out_r!r}"

# Remove lib_0999.jar (unseen 999-JAR set) -> must miss super-index (sidx=build) and not resolve pkg999.TailLib
cp_removed = "@" + os.path.join(work, "cp_removed.argfile")
tail_java = os.path.join(work, "src/TailUser.java")
out_rm1 = os.path.join(work, "out_rm1")
rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--stats", "-d", out_rm1, cp_removed, dup_java])
assert rc == 0 and "sidx=build" in err, f"expected remove-JAR sidx=build: {err}"
out_rm2 = os.path.join(work, "out_rm2")
rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--stats", "-d", out_rm2, cp_removed, tail_java])
if rc == 0:
    rc_r, out_r, _, _ = run_timed([java_bin, "-Xverify:all", "-cp", out_rm2 + ":" + os.path.join(work, "jars/lib_0999.jar"), "TailUser"])
    assert rc_r != 0 or out_r.strip() != "TAIL=999", f"TailLib unexpectedly resolved after lib_0999.jar removal: rc={rc_r} out={out_r!r}"
print("[Test 3] PASS: sub-second edit, add-JAR, and remove-JAR invalidation verified")

# --- Test 4: Corrupt / truncated .mcjsidx silent recovery ---
# Ensure clean super-index for current cp_arg (note: lib_0001 was edited in Test 3 so key updated!)
sidx_before = set(glob.glob(os.path.join(cache_dir, "sidx-*.mcjsidx")))
rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--stats", "-d", out_warm, cp_arg, app_java])
assert rc == 0
# Find the newest .mcjsidx (corresponding to current cp_arg after Test 3's lib_0001 edit)
sidx_all = glob.glob(os.path.join(cache_dir, "sidx-*.mcjsidx"))
# Re-run once with a fresh single-entry cache subdir so we know the exact active .mcjsidx deterministically
corrupt_cache = os.path.join(work, "corrupt_cache")
os.makedirs(corrupt_cache)
env_corrupt = dict(os.environ, MCJ_CACHE_DIR=corrupt_cache)
rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--stats", "-d", out_warm, cp_arg, app_java], env=env_corrupt)
assert rc == 0 and "sidx=build" in err
c_sidx_list = glob.glob(os.path.join(corrupt_cache, "sidx-*.mcjsidx"))
assert len(c_sidx_list) == 1
sidx_target = c_sidx_list[0]

# 4a: Truncate to 50 bytes
with open(sidx_target, "r+b") as f:
    f.truncate(50)
out_c1 = os.path.join(work, "out_corrupt1")
rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--stats", "-d", out_c1, cp_arg, app_java], env=env_corrupt)
assert rc == 0 and "sidx=build" in err and dir_sha256(out_c1) == h_nosidx, f"truncation recovery failed: {err}"

# 4b: Corrupt magic bytes
with open(sidx_target, "r+b") as f:
    f.seek(0)
    f.write(b"BAD!")
out_c2 = os.path.join(work, "out_corrupt2")
rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--stats", "-d", out_c2, cp_arg, app_java], env=env_corrupt)
assert rc == 0 and "sidx=build" in err and dir_sha256(out_c2) == h_nosidx, f"magic recovery failed: {err}"

# 4c: Corrupt footer bytes
sz = os.path.getsize(sidx_target)
with open(sidx_target, "r+b") as f:
    f.seek(sz - 8)
    f.write(b"\xde\xad\xbe\xef\xca\xfe\xba\xbe")
out_c3 = os.path.join(work, "out_corrupt3")
rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--stats", "-d", out_c3, cp_arg, app_java], env=env_corrupt)
assert rc == 0 and "sidx=build" in err and dir_sha256(out_c3) == h_nosidx, f"footer recovery failed: {err}"

# 4d: Corrupt class_ht_cap (non-power-of-two)
with open(sidx_target, "r+b") as f:
    f.seek(32)
    f.write(struct.pack("<Q", 12345))
out_c4 = os.path.join(work, "out_corrupt4")
rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--stats", "-d", out_c4, cp_arg, app_java], env=env_corrupt)
assert rc == 0 and "sidx=build" in err and dir_sha256(out_c4) == h_nosidx, f"ht_cap recovery failed: {err}"

# 4e: Corrupt hash-table and PkgRecord offsets to UINT64_MAX - 3 / UINT64_MAX - 1 (must not wrap or SIGSEGV)
with open(sidx_target, "r+b") as f:
    hdr = f.read(96)
    _, _, _, _, _, cls_cap, _, pkg_cap, cls_ht_off, pkg_ht_off, _, pkg_data_off, _ = struct.unpack("<IIQQQQQQQQQQQ", hdr)
    # First corrupt PkgRecord class_rec_offs entries (keeps PkgHashSlot valid so loop checks coff)
    f.seek(pkg_ht_off)
    pkg_ht_orig = f.read(pkg_cap * 24)
    for i in range(pkg_cap):
        rec_off = struct.unpack_from("<Q", pkg_ht_orig, i * 24 + 8)[0]
        rec_cnt = struct.unpack_from("<I", pkg_ht_orig, i * 24 + 16)[0]
        if rec_off != 0 and rec_cnt > 0:
            f.seek(rec_off)
            plen = struct.unpack("<H", f.read(2))[0]
            f.seek(rec_off + 2 + plen + 4)
            f.write(struct.pack("<Q", 0xFFFFFFFFFFFFFFFC))
out_c5a = os.path.join(work, "out_corrupt5a")
rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--stats", "-d", out_c5a, cp_arg, app_java], env=env_corrupt)
assert rc >= 0 and rc < 128, f"wraparound PkgRecord coff corruption crashed with signal: rc={rc} err={err}"

with open(sidx_target, "r+b") as f:
    f.seek(cls_ht_off)
    cls_ht = bytearray(f.read(cls_cap * 16))
    for i in range(cls_cap):
        rec_off = struct.unpack_from("<Q", cls_ht, i * 16 + 8)[0]
        if rec_off != 0:
            struct.pack_into("<Q", cls_ht, i * 16 + 8, 0xFFFFFFFFFFFFFFFC)
    f.seek(cls_ht_off)
    f.write(cls_ht)
    pkg_ht = bytearray(pkg_ht_orig)
    for i in range(pkg_cap):
        rec_off = struct.unpack_from("<Q", pkg_ht, i * 24 + 8)[0]
        if rec_off != 0:
            struct.pack_into("<Q", pkg_ht, i * 24 + 8, 0xFFFFFFFFFFFFFFFE)
    f.seek(pkg_ht_off)
    f.write(pkg_ht)
out_c5b = os.path.join(work, "out_corrupt5b")
rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--stats", "-d", out_c5b, cp_arg, app_java], env=env_corrupt)
assert rc >= 0 and rc < 128, f"wraparound hash-slot corruption crashed with signal: rc={rc} err={err}"
print("[Test 4] PASS: truncated, bad-magic, bad-footer, bad-ht-cap, and wraparound-slot .mcjsidx safety verified")

# --- Test 5: --super-index force (< 16 JARs) & --no-cache (zero disk writes) ---
small_cache = os.path.join(work, "small_cache")
os.makedirs(small_cache)
env_small = dict(os.environ, MCJ_CACHE_DIR=small_cache)
small_cp = os.path.join(work, "jars/lib_0000.jar") + ":" + os.path.join(work, "jars/lib_0001.jar")
out_small = os.path.join(work, "out_small")
rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--super-index", "--stats",
                           "-cp", small_cp, "-d", out_small, dup_java], env=env_small)
assert rc == 0 and "sidx=build" in err, f"force --super-index failed: {err}"
assert len(glob.glob(os.path.join(small_cache, "sidx-*.mcjsidx"))) == 1
rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--super-index", "--stats",
                           "-cp", small_cp, "-d", out_small, dup_java], env=env_small)
assert rc == 0 and "sidx=hit" in err, f"force --super-index hit failed: {err}"

nocache_dir = os.path.join(work, "nocache_dir")
os.makedirs(nocache_dir)
env_nc = dict(os.environ, MCJ_CACHE_DIR=nocache_dir)
out_nc = os.path.join(work, "out_nocache")
rc, _, err, _ = run_timed([mcj_bin, "--no-android", "--no-java-fallback", "--no-cache", "--stats",
                           "-cp", small_cp, "-d", out_nc, dup_java], env=env_nc)
assert rc == 0 and "sidx=" not in err, f"--no-cache failed: {err}"
assert os.listdir(nocache_dir) == [], f"--no-cache wrote files to cache dir: {os.listdir(nocache_dir)}"
print("[Test 5] PASS: --super-index force (< 16 JARs) and --no-cache zero-write verified")

# --- Test 6: Persistent worker mode (--worker=line) ---
proc = subprocess.Popen([mcj_bin, "--worker=line"],
                        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

def send_line_req(line_str):
    t0 = time.monotonic()
    proc.stdin.write((line_str + "\n").encode("utf-8"))
    proc.stdin.flush()
    hdr = proc.stdout.readline().decode("utf-8")
    assert hdr.startswith("RESULT "), f"bad worker header: {hdr!r}"
    parts = hdr.strip().split()
    rc_w, out_len, err_len = int(parts[1]), int(parts[2]), int(parts[3])
    out_b = proc.stdout.read(out_len) if out_len else b""
    err_b = proc.stdout.read(err_len) if err_len else b""
    dt_ms = (time.monotonic() - t0) * 1000.0
    return rc_w, out_b.decode("utf-8", "replace"), err_b.decode("utf-8", "replace"), dt_ms

w_out1 = os.path.join(work, "w_out1")
w_out2 = os.path.join(work, "w_out2")
w_out3 = os.path.join(work, "w_out3")
w_out4 = os.path.join(work, "w_out4")
w_out5 = os.path.join(work, "w_out5")
w_out6 = os.path.join(work, "w_out6")

rc1, _, e1, ms1 = send_line_req(f"--no-android --no-java-fallback --stats -d {w_out1} {cp_arg} {app_java}")
assert rc1 == 0 and "sidx=hit" in e1 and dir_sha256(w_out1) == h_nosidx, f"worker req1 failed: {e1}"

rc2, _, e2, ms2 = send_line_req(f"--no-android --no-java-fallback --stats -d {w_out2} {cp_arg} {work}/src/App2.java")
assert rc2 == 0 and "sidx=reuse" in e2, f"worker req2 expected sidx=reuse: {e2}"

rc3, _, e3, ms3 = send_line_req(f"--no-android --no-java-fallback --stats -d {w_out3} {cp_arg} {work}/src/Broken.java")
assert rc3 != 0 and "error:" in e3, f"worker req3 expected compile error: rc={rc3} err={e3}"

rc4, _, e4, ms4 = send_line_req(f"--no-android --no-java-fallback --stats -d {w_out4} {cp_arg} {work}/src/App3.java")
assert rc4 == 0 and "sidx=reuse" in e4, f"worker req4 recovery failed: {e4}"

rc5, _, e5, ms5 = send_line_req(f"--no-android --no-java-fallback --stats -d {w_out5} {cp_arg} {work}/src/AppLeakCheck.java")
if rc5 == 0:
    rc_l, out_l, _, _ = run_timed([java_bin, "-Xverify:all", "-cp", w_out5 + ":" + w_out2, "AppLeakCheck"])
    assert rc_l != 0 or out_l.strip() != "LEAK=4242", f"worker leaked source class leakpkg.App2 across requests: rc={rc_l} out={out_l!r}"

# Edit jar_0001 while worker is running and send reordered request
rewrite_jar1_dup(os.path.join(work, "dup444/demo/Dup.class"))
rc6, _, e6, ms6 = send_line_req(f"--no-android --no-java-fallback --stats -d {w_out6} {cp_reord} {dup_java}")
assert rc6 == 0 and "sidx=build" in e6, f"worker req6 expected invalidation rebuild: {e6}"
rc_j, out_j, err_j, _ = run_timed([java_bin, "-Xverify:all", "-cp", w_out6 + ":" + os.path.join(work, "jars/lib_0001.jar"), "DupCheck"])
assert rc_j == 0 and out_j.strip() == "DUP=444", f"expected DUP=444 from live-invalidated worker, got {out_j!r}"

proc.stdin.close()
assert proc.wait(timeout=10) == 0, f"worker clean EOF exit failed: rc={proc.returncode}"
print(f"[Test 6] PASS: --worker=line (req1={ms1:.1f}ms, reuse req2={ms2:.1f}ms, reuse req4={ms4:.1f}ms, error recovery, no source leak, live JAR invalidation, clean EOF)")

# --- Test 7a: Persistent worker mode (--worker=pool binary framing) ---
pproc = subprocess.Popen([mcj_bin, "--worker=pool"],
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

def send_pool_req(cwd_str, env_pairs, argv_list):
    def field(b):
        return struct.pack(">I", len(b)) + b
    body = bytearray()
    body += field(cwd_str.encode("utf-8"))
    body += struct.pack(">I", len(env_pairs))
    for kv in env_pairs:
        body += field(kv.encode("utf-8"))
    for a in argv_list:
        body += a.encode("utf-8") + b"\x00"
    t0 = time.monotonic()
    pproc.stdin.write(field(bytes(body)))
    pproc.stdin.flush()
    hdr = pproc.stdout.read(4)
    assert len(hdr) == 4, "pool worker EOF reading frame length"
    flen = struct.unpack(">I", hdr)[0]
    resp = pproc.stdout.read(flen)
    assert len(resp) == flen, "pool worker truncated reply"
    dt_ms = (time.monotonic() - t0) * 1000.0
    rc_p, out_len = struct.unpack(">II", resp[:8])
    out_p = resp[8:8 + out_len].decode("utf-8", "replace")
    err_p = resp[8 + out_len:].decode("utf-8", "replace")
    return rc_p, out_p, err_p, dt_ms

p_out1 = os.path.join(work, "p_out1")
p_out2 = os.path.join(work, "p_out2")
# Note: Test 6 updated lib_0001.jar, so cp_arg builds a fresh .mcjsidx here (sidx=build),
# then subsequent pool requests hit in-RAM reuse (sidx=reuse) and Test 7b hits sidx=hit!
rcp1, _, ep1, msp1 = send_pool_req(work, [f"MCJ_CACHE_DIR={cache_dir}"],
                                   ["--no-android", "--no-java-fallback", "--stats", "-d", "p_out1", "@cp.argfile", "src/App.java"])
assert rcp1 == 0 and ("sidx=build" in ep1 or "sidx=hit" in ep1) and dir_sha256(p_out1) == h_nosidx, f"pool req1 failed: {ep1}"

rcp2, _, ep2, msp2 = send_pool_req(work, [f"MCJ_CACHE_DIR={cache_dir}"],
                                   ["--no-android", "--no-java-fallback", "--stats", "-d", "p_out2", "@cp.argfile", "src/App2.java"])
assert rcp2 == 0 and "sidx=reuse" in ep2, f"pool req2 reuse failed: {ep2}"

rcp3, _, ep3, msp3 = send_pool_req(work, [f"MCJ_CACHE_DIR={cache_dir}"],
                                   ["--no-android", "--no-java-fallback", "-d", "p_out_err", "@cp.argfile", "src/Broken.java"])
assert rcp3 != 0 and "error:" in ep3, f"pool req3 expected error: rc={rcp3} err={ep3}"

rcp4, _, ep4, msp4 = send_pool_req(work, [f"MCJ_CACHE_DIR={cache_dir}"],
                                   ["--no-android", "--no-java-fallback", "--stats", "-d", "p_out4", "@cp.argfile", "src/App3.java"])
assert rcp4 == 0 and "sidx=reuse" in ep4, f"pool req4 recovery failed: {ep4}"

pproc.stdin.close()
assert pproc.wait(timeout=10) == 0, f"pool worker clean EOF exit failed: rc={pproc.returncode}"
print(f"[Test 7a] PASS: --worker=pool binary framing (req1={msp1:.1f}ms, reuse req2={msp2:.1f}ms, reuse req4={msp4:.1f}ms, relative cwd, per-job env, clean EOF)")

# --- Test 7b: Live mcj-nos pool --exec integration (when mcj-nos binary is built) ---
if os.path.isfile(mcj_nos_bin) and os.access(mcj_nos_bin, os.X_OK):
    pool_dir = os.path.join(work, "nos_pool")
    os.makedirs(pool_dir, mode=0o700)
    os.chmod(pool_dir, 0o700)
    try:
        rc_s, _, err_s, _ = run_timed([
            mcj_nos_bin, "pool", "start", pool_dir, "--daemon",
            "--exec", mcj_bin, "--exec-arg", "--worker=pool",
            "--workers", "1", "--idle-timeout", "30"
        ])
        assert rc_s == 0, f"mcj-nos pool start failed: {err_s}"

        nos_out1 = os.path.join(work, "nos_out1")
        nos_out2 = os.path.join(work, "nos_out2")
        rcn1, _, en1, msn1 = run_timed([
            mcj_nos_bin, "pool", "run", pool_dir, "--cwd", work,
            "--env", f"MCJ_CACHE_DIR={cache_dir}", "--",
            "--no-android", "--no-java-fallback", "--stats",
            "-d", "nos_out1", "@cp.argfile", "src/App.java"
        ])
        assert rcn1 == 0 and "sidx=hit" in en1 and dir_sha256(nos_out1) == h_nosidx, f"nos pool job1 failed: {en1}"

        rcn2, _, en2, msn2 = run_timed([
            mcj_nos_bin, "pool", "run", pool_dir, "--cwd", work,
            "--env", f"MCJ_CACHE_DIR={cache_dir}", "--",
            "--no-android", "--no-java-fallback", "--stats",
            "-d", "nos_out2", "@cp.argfile", "src/App2.java"
        ])
        assert rcn2 == 0 and "sidx=reuse" in en2, f"nos pool job2 reuse failed: {en2}"

        rcn3, _, en3, msn3 = run_timed([
            mcj_nos_bin, "pool", "run", pool_dir, "--cwd", work,
            "--env", f"MCJ_CACHE_DIR={cache_dir}", "--",
            "--no-android", "--no-java-fallback",
            "-d", "nos_out_err", "@cp.argfile", "src/Broken.java"
        ])
        assert rcn3 != 0 and "error:" in en3, f"nos pool job3 expected error: rc={rcn3} err={en3}"
        print(f"[Test 7b] PASS: mcj-nos pool --exec end-to-end (job1={msn1:.1f}ms, reuse job2={msn2:.1f}ms, error job3 ok)")
    finally:
        subprocess.run([mcj_nos_bin, "pool", "--shutdown", pool_dir],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
else:
    print("[Test 7b] SKIP: mcj-nos binary not built")

print("=== ALL FR-64 TESTS PASSED ===")
PY
