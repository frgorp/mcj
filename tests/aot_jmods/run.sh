#!/usr/bin/env bash
# Regression tests for FR-38:
#  1. --jdk-home on-demand pure-Java jmods/*.jmod compilation & native-boundary diagnostics
#  2. URLClassLoader.getResourceAsStream / getResource (JAR + dir + ordering + fallback + GC + parent)
#  3. use_baked_jars guard & warning diagnostic (tree-shaking preserved without loadClass/findClass)
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
export MCJ_RUNTIME_DIR=${MCJ_RUNTIME_DIR:-$root/src/native/runtime}

t=$(mktemp -d "${TMPDIR:-/tmp}/mcj-aot-jmods.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export MCJ_CACHE_DIR="${MCJ_CACHE_DIR:-$t/cache}"
export MCJ_PLUGIN_CACHE="$t/plugin-cache"

jdk=""
for cand in "${JDK_HOME:-}" "${JAVA_HOME:-}" \
            "/usr/lib/jvm/java-21-openjdk-amd64" \
            "/usr/lib/jvm/java-17-openjdk-amd64" \
            "$HOME/.cache/mulingo-toolchain/jdk-17"; do
    if [[ -n "$cand" && -d "$cand/jmods" ]] && ls "$cand/jmods"/*.jmod >/dev/null 2>&1; then
        jdk="$cand"
        break
    fi
done

javac_bin="${jdk:+$jdk/bin/javac}"
java_bin="${jdk:+$jdk/bin/java}"
jar_bin="${jdk:+$jdk/bin/jar}"
[[ -x "${javac_bin:-}" ]] || javac_bin=$(command -v javac)
[[ -x "${java_bin:-}" ]] || java_bin=$(command -v java)
[[ -x "${jar_bin:-}" ]] || jar_bin=$(command -v jar)

mkdir -p "$t"/{jmod_src,jmod_cls,fake_jdk/jmods,empty_jdk/jmods,synth_src/java/testfr38,synth_cls}

# ---------------------------------------------------------------------------
# 1. --jdk-home validation
# ---------------------------------------------------------------------------
cat >"$t/jmod_src/Tiny.java" <<'JAVA'
public class Tiny {
    public static void main(String[] args) { System.out.println("ok"); }
}
JAVA
"$javac_bin" --release 17 -d "$t/jmod_cls" "$t/jmod_src/Tiny.java"

if "$mcj" aot --jdk-home "$t/does-not-exist" --main Tiny --emit-llvm "$t/jmod_cls" -o "$t/x.ll" >"$t/err" 2>&1; then
    echo "FAIL: missing --jdk-home succeeded" >&2; exit 1
fi
grep -q "does not contain a jmods/ directory" "$t/err" || { cat "$t/err" >&2; exit 1; }

if "$mcj" aot --jdk-home "$t/empty_jdk" --main Tiny --emit-llvm "$t/jmod_cls" -o "$t/x.ll" >"$t/err" 2>&1; then
    echo "FAIL: empty jmods/ succeeded" >&2; exit 1
fi
grep -q "no .jmod files" "$t/err" || { cat "$t/err" >&2; exit 1; }
echo "PASS: --jdk-home validation"

# ---------------------------------------------------------------------------
# 1b. Synthetic JMOD (4-byte JM\x01\x00 preamble): unreachable vs reachable ACC_NATIVE
# ---------------------------------------------------------------------------
cat >"$t/synth_src/java/testfr38/Hybrid.java" <<'JAVA'
package java.testfr38;
public final class Hybrid {
    public static int pure(int x) { return x * 3 + 7; }
    public static native int missingNative(int x);
}
JAVA
"$javac_bin" --patch-module "java.base=$t/synth_src" -d "$t/synth_cls" \
    "$t/synth_src/java/testfr38/Hybrid.java"
python3 - "$t/synth_cls/java/testfr38/Hybrid.class" "$t/fake_jdk/jmods/java.testfr38.jmod" <<'PY'
import sys, zipfile, io
buf = io.BytesIO()
with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
    zf.write(sys.argv[1], "classes/java/testfr38/Hybrid.class")
with open(sys.argv[2], "wb") as f:
    f.write(b"JM\x01\x00" + buf.getvalue())
PY

cat >"$t/jmod_src/UsePure.java" <<'JAVA'
public class UsePure {
    public static void main(String[] args) {
        System.out.println(java.testfr38.Hybrid.pure(14));
    }
}
JAVA
cat >"$t/jmod_src/UseNative.java" <<'JAVA'
public class UseNative {
    static int mid(int v) { return java.testfr38.Hybrid.missingNative(v); }
    public static void main(String[] args) { System.out.println(mid(5)); }
}
JAVA
"$javac_bin" --patch-module "java.base=$t/synth_src" --add-exports "java.base/java.testfr38=ALL-UNNAMED" \
    -d "$t/jmod_cls" "$t/jmod_src/UsePure.java" "$t/jmod_src/UseNative.java"

# Pure-only call succeeds even though Hybrid declares an unreachable ACC_NATIVE method.
nice -n19 "$mcj" aot --jdk-home "$t/fake_jdk" --main UsePure --stats -O1 -j8 \
    "$t/jmod_cls" -o "$t/use_pure" >"$t/pure.log" 2>&1
[[ $("$t/use_pure") == "49" ]] || { echo "FAIL: UsePure output mismatch" >&2; exit 1; }
grep -q "jmod 1/1" "$t/pure.log" || { cat "$t/pure.log" >&2; exit 1; }

# Reachable ACC_NATIVE method fails cleanly at compile time with class + method + caller chain.
if "$mcj" aot --jdk-home "$t/fake_jdk" --main UseNative --emit-llvm \
    "$t/jmod_cls" -o "$t/use_native.ll" >"$t/nat.log" 2>&1; then
    echo "FAIL: UseNative unexpectedly succeeded" >&2; exit 1
fi
grep -q "java.testfr38.Hybrid.missingNative(I)I" "$t/nat.log" || { cat "$t/nat.log" >&2; exit 1; }
grep -q "caller chain:" "$t/nat.log" || { cat "$t/nat.log" >&2; exit 1; }
grep -q "UseNative.mid(I)I -> java.testfr38.Hybrid.missingNative(I)I" "$t/nat.log" || { cat "$t/nat.log" >&2; exit 1; }

# Without --jdk-home, Tiny emits identical IR across runs and does not load jmod.
"$mcj" aot --main Tiny --emit-llvm "$t/jmod_cls" -o "$t/tiny1.ll"
"$mcj" aot --main Tiny --emit-llvm "$t/jmod_cls" -o "$t/tiny2.ll"
cmp "$t/tiny1.ll" "$t/tiny2.ll"
echo "PASS: synthetic jmod (JM header, unreachable native pruned, reachable native refused)"

# ---------------------------------------------------------------------------
# 1c. Real JDK jmods: java.time.*, javax.lang.model.*, javax.xml.*, defineClass guard
# ---------------------------------------------------------------------------
if [[ -n "$jdk" ]]; then
    cat >"$t/jmod_src/RealJmods.java" <<'JAVA'
import java.time.DayOfWeek;
import java.time.Duration;
import java.time.Month;
import java.time.Period;
import java.time.temporal.ValueRange;
import javax.lang.model.element.ElementKind;
import javax.lang.model.element.Modifier;
import javax.lang.model.type.TypeKind;
import javax.tools.Diagnostic;
import javax.xml.XMLConstants;
import javax.xml.namespace.QName;
public class RealJmods {
    public static void main(String[] args) {
        // Builtin-compatible Duration interop alongside .jmod-loaded java.time.* types.
        Duration d = Duration.ofSeconds(9910);
        Period p = Period.of(1, 2, 3);
        ValueRange vr = ValueRange.of(1, 31);
        QName q = new QName(XMLConstants.XML_NS_URI, "space", "xml");
        System.out.println(
            d.toString() + "|" + d.getSeconds() + "|" + Duration.ofMillis(1500).toMillis() + "|" +
            d.isZero() + "|" + d.isNegative() + "|" +
            p.toString() + "|" + vr.isValidValue(15) + "|" + vr.isValidValue(32) + "|" +
            DayOfWeek.MONDAY.plus(4) + "|" + Month.FEBRUARY.length(true) + "|" +
            ElementKind.INTERFACE.isInterface() + "|" + Modifier.FINAL + "|" +
            TypeKind.DOUBLE.isPrimitive() + "|" + Diagnostic.Kind.WARNING + "|" +
            q.toString() + "|" + q.getLocalPart() + "|" + q.getPrefix()
        );
    }
}
JAVA
    cat >"$t/jmod_src/SealedDefine.java" <<'JAVA'
public class SealedDefine extends ClassLoader {
    public static void main(String[] args) {
        System.out.println(new SealedDefine().defineClass("X", new byte[0], 0, 0));
    }
}
JAVA
    "$javac_bin" --release 17 -d "$t/jmod_cls" "$t/jmod_src/RealJmods.java" "$t/jmod_src/SealedDefine.java"
    ref=$("$java_bin" -cp "$t/jmod_cls" RealJmods)
    for gc in stw none; do
        nice -n19 "$mcj" aot --jdk-home "$jdk" --main RealJmods --gc="$gc" --stats -O1 -j8 \
            "$t/jmod_cls" -o "$t/real_jmods_$gc" >"$t/real_$gc.log" 2>&1
        grep -q "jmod " "$t/real_$gc.log" || { cat "$t/real_$gc.log" >&2; exit 1; }
        got=$("$t/real_jmods_$gc")
        if [[ "$got" != "$ref" ]]; then
            echo "FAIL: RealJmods ($gc) expected '$ref', got '$got'" >&2; exit 1
        fi
    done

    # Sealed-world defineClass refusal stays intact with --jdk-home (without --open-world).
    if "$mcj" aot --jdk-home "$jdk" --main SealedDefine --emit-llvm \
        "$t/jmod_cls" -o "$t/sd.ll" >"$t/sd.log" 2>&1; then
        echo "FAIL: SealedDefine with --jdk-home unexpectedly succeeded" >&2; exit 1
    fi
    grep -q "defineClass" "$t/sd.log" || { cat "$t/sd.log" >&2; exit 1; }

    echo "PASS: real JDK jmods (java.time, javax.lang.model, javax.xml, defineClass guard; jdk=$jdk)"
else
    echo "SKIP: real JDK jmods (no JDK with jmods/ found)"
fi

# ---------------------------------------------------------------------------
# 2. URLClassLoader.getResourceAsStream & getResource
# ---------------------------------------------------------------------------
mkdir -p "$t"/res/{host/pkg,j1/foo,j2/foo,dir/sub,parent}
printf 'from-host' >"$t/res/host/shared.txt"
printf 'host-only' >"$t/res/host/host.txt"
printf 'from-jar1' >"$t/res/j1/shared.txt"
printf 'from-jar2' >"$t/res/j2/shared.txt"
printf 'jar2-only' >"$t/res/j2/only2.txt"
printf 'from-dir' >"$t/res/dir/sub/d.txt"
printf 'secret-parent' >"$t/res/escape.txt"
printf 'from-parent-jar' >"$t/res/parent/shared.txt"
printf 'parent-only' >"$t/res/parent/ponly.txt"
cp "$t/jmod_cls/Tiny.class" "$t/res/j1/foo/Bar.class"

"$jar_bin" cf "$t/res/j1.jar" -C "$t/res/j1" .
"$jar_bin" cf "$t/res/j2.jar" -C "$t/res/j2" .
"$jar_bin" cf "$t/res/parent.jar" -C "$t/res/parent" .

cat >"$t/res/ResApp.java" <<'JAVA'
import java.io.*;
import java.net.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.Arrays;

public class ResApp {
    static String readStr(InputStream is) throws Exception {
        if (is == null) return "<null>";
        try (InputStream s = is) {
            return new String(s.readAllBytes(), StandardCharsets.UTF_8);
        }
    }
    public static void main(String[] args) throws Exception {
        File j1 = new File(args[0]);
        File j2 = new File(args[1]);
        File dir = new File(args[2]);
        byte[] expectedClass = Files.readAllBytes(Paths.get(args[3]));
        File parentJar = args.length > 4 ? new File(args[4]) : null;

        URL[] urls = new URL[]{ j1.toURI().toURL(), j2.toURI().toURL(), dir.toURI().toURL() };
        try (URLClassLoader cl = new URLClassLoader(urls)) {
            // JAR1 beats JAR2 and embedded host resource
            System.out.println("shared=" + readStr(cl.getResourceAsStream("shared.txt")));
            System.out.println("only2=" + readStr(cl.getResourceAsStream("only2.txt")));
            System.out.println("dir=" + readStr(cl.getResourceAsStream("sub/d.txt")));
            System.out.println("host=" + readStr(cl.getResourceAsStream("host.txt")));
            System.out.println("missing=" + readStr(cl.getResourceAsStream("no/such.txt")));
            System.out.println("escape=" + readStr(cl.getResourceAsStream("../escape.txt")));

            // Exact classfile bytes (trace_event_adder MethodCheckerClassAdapter pattern)
            byte[] gotClass;
            try (InputStream is = cl.getResourceAsStream("foo/Bar.class")) {
                gotClass = is == null ? null : is.readAllBytes();
            }
            System.out.println("clsMatch=" + Arrays.equals(expectedClass, gotClass));

            // getResource URLs
            URL uJar = cl.getResource("foo/Bar.class");
            URL uDir = cl.getResource("sub/d.txt");
            URL uMiss = cl.getResource("no/such.txt");
            System.out.println("uJar=" + (uJar != null && uJar.getProtocol().equals("jar") &&
                uJar.toString().startsWith("jar:file:") && uJar.toString().endsWith("!/foo/Bar.class")));
            System.out.println("uDir=" + (uDir != null && uDir.getProtocol().equals("file") &&
                uDir.toString().endsWith("/sub/d.txt")));
            System.out.println("uMiss=" + (uMiss == null));

            // Exercise GC rooting across repeated lookups
            for (int i = 0; i < 64; i++) {
                if ((i & 15) == 0) System.gc();
                try (InputStream is = cl.getResourceAsStream("shared.txt")) {
                    if (is == null || is.readAllBytes().length != 9) throw new AssertionError("gc corrupt " + i);
                }
            }
            System.out.println("gcStress=ok");
        }

        if (parentJar != null) {
            try (URLClassLoader parent = new URLClassLoader(new URL[]{ parentJar.toURI().toURL() });
                 URLClassLoader child = new URLClassLoader(new URL[]{ j1.toURI().toURL() }, parent)) {
                System.out.println("pShared=" + readStr(child.getResourceAsStream("shared.txt")));
                System.out.println("pOnly=" + readStr(child.getResourceAsStream("ponly.txt")));
                System.out.println("cCls=" + (child.getResourceAsStream("foo/Bar.class") != null));
            }
        }
    }
}
JAVA
"$javac_bin" --release 17 -d "$t/res/host" "$t/res/ResApp.java"
"$jar_bin" cfe "$t/res/app.jar" ResApp -C "$t/res/host" .

expected_sealed=$'shared=from-jar1\nonly2=jar2-only\ndir=from-dir\nhost=host-only\nmissing=<null>\nescape=<null>\nclsMatch=true\nuJar=true\nuDir=true\nuMiss=true\ngcStress=ok'
for gc in stw none; do
    nice -n19 "$mcj" aot -O1 -j8 --gc="$gc" "$t/res/app.jar" -o "$t/res/app_$gc"
    extra_flag=()
    [[ "$gc" == stw ]] && extra_flag=(--mcj-gc-arena=1M)
    got=$("$t/res/app_$gc" "${extra_flag[@]}" "$t/res/j1.jar" "$t/res/j2.jar" "$t/res/dir" "$t/jmod_cls/Tiny.class")
    if [[ "$got" != "$expected_sealed" ]]; then
        echo "FAIL: ResApp ($gc) got:" >&2
        echo "$got" >&2
        exit 1
    fi
done

# Open-world parent URLClassLoader delegation
nice -n19 "$mcj" aot --open-world -O1 -j8 "$t/res/app.jar" -o "$t/res/app_ow"
got_ow=$("$t/res/app_ow" --mcj-gc-arena=1M "$t/res/j1.jar" "$t/res/j2.jar" "$t/res/dir" "$t/jmod_cls/Tiny.class" "$t/res/parent.jar")
expected_ow="${expected_sealed}"$'\npShared=from-parent-jar\npOnly=parent-only\ncCls=true'
if [[ "$got_ow" != "$expected_ow" ]]; then
    echo "FAIL: ResApp (--open-world parent) got:" >&2
    echo "$got_ow" >&2
    exit 1
fi
echo "PASS: URLClassLoader.getResourceAsStream & getResource (stw, none, open-world parent)"

# ---------------------------------------------------------------------------
# 3. use_baked_jars guard & diagnostic
# ---------------------------------------------------------------------------
mkdir -p "$t"/bg/{wrap,lib,wrap_load}
cat >"$t/bg/Used.java" <<'JAVA'
package bg;
import java.net.*;
public class Used {
    public static int run(URL[] u) throws Exception {
        try (URLClassLoader cl = new URLClassLoader(u)) {
            return cl.getResourceAsStream("nope") == null ? 1 : 0;
        }
    }
}
JAVA
cat >"$t/bg/UnusedHeavy.java" <<'JAVA'
package bg;
public class UnusedHeavy {
    public static String marker() { return "UNUSED_HEAVY_MARKER"; }
}
JAVA
cat >"$t/bg/Wrap.java" <<'JAVA'
package bg;
import java.net.URL;
public class Wrap {
    public static void main(String[] args) throws Exception {
        System.out.println(Used.run(new URL[0]));
    }
}
JAVA
cat >"$t/bg/WrapLoad.java" <<'JAVA'
package bg;
import java.net.*;
public class WrapLoad {
    public static void main(String[] args) throws Exception {
        try (URLClassLoader cl = new URLClassLoader(new URL[0])) {
            System.out.println(cl.loadClass(args[0]));
        }
    }
}
JAVA
"$javac_bin" --release 17 -d "$t/bg/lib" "$t/bg/Used.java" "$t/bg/UnusedHeavy.java"
"$javac_bin" --release 17 -cp "$t/bg/lib" -d "$t/bg/wrap" "$t/bg/Wrap.java"
"$javac_bin" --release 17 -cp "$t/bg/lib" -d "$t/bg/wrap_load" "$t/bg/WrapLoad.java"
"$jar_bin" cf "$t/bg/lib.jar" -C "$t/bg/lib" .
"$jar_bin" cfe "$t/bg/wrap.jar" bg.Wrap -C "$t/bg/wrap" .
"$jar_bin" cfe "$t/bg/wrap_load.jar" bg.WrapLoad -C "$t/bg/wrap_load" .

# Positional multi-JAR where lib.jar only constructs URLClassLoader + getResourceAsStream (no loadClass):
# tree-shaking stays ENABLED and no warning is printed!
"$mcj" aot --emit-llvm "$t/bg/wrap.jar" "$t/bg/lib.jar" -o "$t/bg/auto_noload.ll" 2>"$t/bg/auto_noload.err"
if grep -q "UnusedHeavy" "$t/bg/auto_noload.ll"; then
    echo "FAIL: auto mode without loadClass retained UnusedHeavy" >&2; exit 1
fi
if grep -q "mcj_baked_plugins" "$t/bg/auto_noload.ll"; then
    echo "FAIL: auto mode without loadClass emitted mcj_baked_plugins" >&2; exit 1
fi
if grep -q "retaining all" "$t/bg/auto_noload.err"; then
    echo "FAIL: unexpected retaining-all warning without loadClass" >&2; exit 1
fi

# Explicit --bake-plugins retains UnusedHeavy silently.
"$mcj" aot --bake-plugins --emit-llvm "$t/bg/wrap.jar" "$t/bg/lib.jar" -o "$t/bg/explicit.ll" 2>"$t/bg/explicit.err"
grep -q "UnusedHeavy" "$t/bg/explicit.ll" || { echo "FAIL: --bake-plugins did not retain UnusedHeavy" >&2; exit 1; }
if grep -q "retaining all" "$t/bg/explicit.err"; then
    echo "FAIL: --bake-plugins should silence warning" >&2; exit 1
fi

# Positional multi-JAR WITH URLClassLoader.loadClass: retains UnusedHeavy AND prints clear warning.
"$mcj" aot --emit-llvm "$t/bg/wrap_load.jar" "$t/bg/lib.jar" -o "$t/bg/auto_load.ll" 2>"$t/bg/auto_load.err"
grep -q "UnusedHeavy" "$t/bg/auto_load.ll" || { echo "FAIL: auto mode with loadClass dropped UnusedHeavy" >&2; exit 1; }
grep -q "baked-plugins: retaining all" "$t/bg/auto_load.err" || { cat "$t/bg/auto_load.err" >&2; exit 1; }
grep -q "lib.jar" "$t/bg/auto_load.err" || { cat "$t/bg/auto_load.err" >&2; exit 1; }

# --bake-plugins silences the warning on wrap_load too.
"$mcj" aot --bake-plugins --emit-llvm "$t/bg/wrap_load.jar" "$t/bg/lib.jar" -o "$t/bg/explicit_load.ll" 2>"$t/bg/explicit_load.err"
if grep -q "retaining all" "$t/bg/explicit_load.err"; then
    echo "FAIL: --bake-plugins did not silence warning on wrap_load" >&2; exit 1
fi

# --no-bake-plugins and -cp both tree-shake UnusedHeavy with no warning.
"$mcj" aot --no-bake-plugins --emit-llvm "$t/bg/wrap_load.jar" "$t/bg/lib.jar" -o "$t/bg/nobake.ll" 2>"$t/bg/nobake.err"
"$mcj" aot --emit-llvm -cp "$t/bg/lib.jar" "$t/bg/wrap_load.jar" -o "$t/bg/cp.ll" 2>"$t/bg/cp.err"
if grep -q "UnusedHeavy" "$t/bg/nobake.ll" "$t/bg/cp.ll"; then
    echo "FAIL: --no-bake-plugins or -cp retained UnusedHeavy" >&2; exit 1
fi
if grep -q "retaining all" "$t/bg/nobake.err" "$t/bg/cp.err"; then
    echo "FAIL: unexpected warning on --no-bake-plugins or -cp" >&2; exit 1
fi
echo "PASS: use_baked_jars guard & diagnostic"

echo "ALL_FR38_TESTS_PASS"
