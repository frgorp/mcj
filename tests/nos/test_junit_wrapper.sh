#!/usr/bin/env bash
# End-to-end test for runner/McjNosJunitWrapper.java + runner/mcj-nos-junit-wrapper.jar
# under real `mcj-nos checkpoint --wait-stdin` and `mcj-nos restore`.
# Overrides: NOS, JAVA_HOME, WRAPPER_JAR.
set -euo pipefail
ulimit -c 0
umask 077

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
nos=${NOS:-$root/build/mcj-nos}
wrapper_jar=${WRAPPER_JAR:-$root/runner/mcj-nos-junit-wrapper.jar}

if [[ ! -x $nos ]]; then
    echo "Building mcj-nos..."
    cmake -S "$root" -B "$root/build" -DCMAKE_BUILD_TYPE=Release >/dev/null
    cmake --build "$root/build" -j4 --target mcj-nos
fi
nos=$(realpath "$nos")

jdk=${JAVA_HOME:-$HOME/.cache/mulingo-toolchain/jdk-17}
if [[ ! -x $jdk/bin/javac ]]; then
    javac_path=$(command -v javac || true)
    if [[ -n $javac_path ]]; then
        jdk=$(dirname "$(dirname "$(readlink -f "$javac_path")")")
    fi
fi
if [[ ! -x $jdk/bin/javac || ! -x $jdk/bin/java || ! -x $jdk/bin/jar ]]; then
    echo "FAIL: JDK 17+ (javac/java/jar) not found; set JAVA_HOME" >&2
    exit 1
fi

t=$(mktemp -d "${TMPDIR:-/tmp}/nos-junit.XXXXXXXX")
trap 'rm -rf "$t"' EXIT

run() { env -i PATH=/usr/bin:/bin HOME="$t" "$@"; }
restore() { run timeout 20 "$nos" restore "$@"; }
now_ms() { date +%s%3N; }

echo "[1/7] Verify McjNosJunitWrapper compiles cleanly (--release 17, zero external deps)"
mkdir -p "$t/verify-cls"
run "$jdk/bin/javac" -J-XX:-UsePerfData --release 17 -encoding UTF-8 -Xlint:all -Werror \
    -d "$t/verify-cls" "$root/runner/McjNosJunitWrapper.java"
[[ -f $wrapper_jar ]] || { echo "FAIL: missing prebuilt $wrapper_jar" >&2; exit 1; }
wrapper_jar=$(realpath "$wrapper_jar")

echo "[2/7] Build self-contained JUnit-style base framework and test fixtures"
mkdir -p "$t/src-base/org/junit/runner" "$t/src-base/sample" "$t/base-cls/sample"

cat > "$t/src-base/org/junit/Test.java" <<'EOF'
package org.junit;

import java.lang.annotation.ElementType;
import java.lang.annotation.Retention;
import java.lang.annotation.RetentionPolicy;
import java.lang.annotation.Target;

@Retention(RetentionPolicy.RUNTIME)
@Target(ElementType.METHOD)
public @interface Test {}
EOF

cat > "$t/src-base/org/junit/runner/WarmupState.java" <<'EOF'
package org.junit.runner;

import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;

public final class WarmupState {
    public static boolean warmed = false;
    public static boolean junitWarmed = false;
    public static String warmupArgs = "";
    public static long checkpointPid = -1;
    public static long initClassClinitPid = -1;
    public static long preloadClassClinitPid = -1;
    public static long warmChecksum = 0;

    public static long selfPid() {
        try {
            return Long.parseLong(Files.readSymbolicLink(Path.of("/proc/self")).toString());
        } catch (Exception e) {
            throw new RuntimeException(e);
        }
    }

    public static void recordWarmup(String[] args) {
        warmed = true;
        warmupArgs = String.join(",", Arrays.asList(args));
        checkpointPid = selfPid();
        long acc = 0;
        for (int i = 0; i < 2_000_000; i++) acc += i;
        warmChecksum = acc;
    }
}
EOF

cat > "$t/src-base/org/junit/runner/WarmupMain.java" <<'EOF'
package org.junit.runner;

public final class WarmupMain {
    public static void main(String[] args) {
        WarmupState.recordWarmup(args);
    }
}
EOF

cat > "$t/src-base/org/junit/runner/JUnitCore.java" <<'EOF'
package org.junit.runner;

import org.junit.Test;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.util.Arrays;
import java.util.Comparator;

public final class JUnitCore {
    public static final class Result {
        private final int runCount;
        private final int failureCount;
        Result(int runCount, int failureCount) {
            this.runCount = runCount;
            this.failureCount = failureCount;
        }
        public boolean wasSuccessful() { return failureCount == 0; }
        public int getRunCount() { return runCount; }
        public int getFailureCount() { return failureCount; }
    }

    public static Result runClasses(Class<?>... classes) {
        int runs = 0;
        int fails = 0;
        for (Class<?> cls : classes) {
            Method[] methods = cls.getDeclaredMethods();
            Arrays.sort(methods, Comparator.comparing(Method::getName));
            for (Method m : methods) {
                if (!m.isAnnotationPresent(Test.class)) continue;
                runs++;
                try {
                    Object inst = cls.getDeclaredConstructor().newInstance();
                    m.setAccessible(true);
                    m.invoke(inst);
                    System.out.println("PASS " + cls.getName() + "#" + m.getName());
                } catch (InvocationTargetException ite) {
                    fails++;
                    Throwable c = ite.getCause() != null ? ite.getCause() : ite;
                    System.out.println("FAIL " + cls.getName() + "#" + m.getName() + ": " + c.getMessage());
                } catch (Throwable t) {
                    fails++;
                    System.out.println("FAIL " + cls.getName() + "#" + m.getName() + ": " + t);
                }
            }
        }
        System.out.println("SUMMARY run=" + runs + " fail=" + fails);
        System.out.flush();
        return new Result(runs, fails);
    }

    public static void main(String[] args) throws Exception {
        ClassLoader tccl = Thread.currentThread().getContextClassLoader();
        Class<?>[] classes = new Class<?>[args.length];
        for (int i = 0; i < args.length; i++) {
            classes[i] = Class.forName(args[i], true, tccl);
        }
        Result r = runClasses(classes);
        System.exit(r.wasSuccessful() ? 0 : 1);
    }
}
EOF

cat > "$t/src-base/org/junit/runner/CallerLoaderRunner.java" <<'EOF'
package org.junit.runner;

/**
 * Simulates a legacy runner that resolves test classes using 1-arg Class.forName(name)
 * (caller defining ClassLoader) rather than Thread.currentThread().getContextClassLoader().
 */
public final class CallerLoaderRunner {
    public static void main(String[] args) throws Exception {
        Class<?>[] classes = new Class<?>[args.length];
        for (int i = 0; i < args.length; i++) {
            classes[i] = Class.forName(args[i]);
        }
        JUnitCore.Result r = JUnitCore.runClasses(classes);
        System.exit(r.wasSuccessful() ? 0 : 1);
    }
}
EOF

cat > "$t/src-base/sample/InitTarget.java" <<'EOF'
package sample;

import org.junit.runner.WarmupState;

public final class InitTarget {
    static {
        WarmupState.initClassClinitPid = WarmupState.selfPid();
    }
    public static void touch() {}
}
EOF

cat > "$t/src-base/sample/PreloadTarget.java" <<'EOF'
package sample;

import org.junit.runner.WarmupState;

public final class PreloadTarget {
    static {
        WarmupState.preloadClassClinitPid = WarmupState.selfPid();
    }
    public static void touch() {}
}
EOF

cat > "$t/src-base/org/junit/ExtraHelper.java" <<'EOF'
package org.junit;

public final class ExtraHelper {
    public static String tag() { return "base-framework"; }
}
EOF

cat > "$t/src-base/sample/WarmupDummyTest.java" <<'EOF'
package sample;

import org.junit.Test;
import org.junit.runner.WarmupState;

public final class WarmupDummyTest {
    @Test
    public void warmsJunitRunner() {
        WarmupState.junitWarmed = true;
    }
}
EOF

cat > "$t/src-base/sample/PassingBaseTest.java" <<'EOF'
package sample;

import org.junit.Test;
import org.junit.runner.WarmupState;

public final class PassingBaseTest {
    @Test
    public void passesWithWarmState() {
        long nowPid = WarmupState.selfPid();
        InitTarget.touch();
        PreloadTarget.touch();
        if (!WarmupState.warmed) throw new AssertionError("not warmed");
        if (!WarmupState.junitWarmed) throw new AssertionError("junit warmup did not run");
        if (!"warm1,warm2".equals(WarmupState.warmupArgs)) {
            throw new AssertionError("bad warmupArgs: " + WarmupState.warmupArgs);
        }
        if (WarmupState.checkpointPid <= 0 || WarmupState.checkpointPid == nowPid) {
            throw new AssertionError("expected new restored PID");
        }
        if (WarmupState.initClassClinitPid != WarmupState.checkpointPid) {
            throw new AssertionError("init-class did not run before checkpoint");
        }
        if (WarmupState.preloadClassClinitPid != nowPid) {
            throw new AssertionError("preload-class unexpectedly initialized before checkpoint");
        }
        System.out.println("WARM_STATE_OK pid=" + nowPid + " ckpt=" + WarmupState.checkpointPid);
    }
}
EOF

cat > "$t/src-base/sample/FailingBaseTest.java" <<'EOF'
package sample;

import org.junit.Test;

public final class FailingBaseTest {
    @Test
    public void failsIntentionally() {
        throw new AssertionError("intentional failure");
    }
}
EOF

cat > "$t/src-base/sample/ShadowHelper.java" <<'EOF'
package sample;

public final class ShadowHelper {
    public static String value() { return "v1-base"; }
}
EOF

cat > "$t/src-base/sample/ShadowedTest.java" <<'EOF'
package sample;

import org.junit.Test;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;

public final class ShadowedTest {
    @Test
    public void checksShadowedVersion() throws Exception {
        String v = ShadowHelper.value();
        String res = "none";
        try (InputStream is = ShadowedTest.class.getResourceAsStream("/sample/config.txt")) {
            if (is != null) res = new String(is.readAllBytes(), StandardCharsets.UTF_8).trim();
        }
        System.out.println("SHADOW=" + v + " RES=" + res);
        if (!"v1-base".equals(v)) throw new AssertionError("expected v1-base, got " + v);
    }
}
EOF

cat > "$t/src-base/sample/ArgsEchoMain.java" <<'EOF'
package sample;

public final class ArgsEchoMain {
    public static void main(String[] args) {
        if (args.length > 0 && "THROW".equals(args[0])) {
            throw new IllegalStateException("uncaught boom");
        }
        System.out.println("PROP_FOO=" + System.getProperty("foo", "<unset>"));
        System.out.println("PROP_EQ=" + System.getProperty("eq.prop", "<unset>"));
        System.out.println("ARGC=" + args.length);
        for (int i = 0; i < args.length; i++) {
            System.out.println("ARG[" + i + "]=" + args[i]);
        }
    }
}
EOF

printf 'v1-res\n' > "$t/base-cls/sample/config.txt"
run "$jdk/bin/javac" -J-XX:-UsePerfData --release 17 -d "$t/base-cls" \
    "$t/src-base/org/junit/Test.java" \
    "$t/src-base/org/junit/ExtraHelper.java" \
    "$t/src-base/org/junit/runner/WarmupState.java" \
    "$t/src-base/org/junit/runner/WarmupMain.java" \
    "$t/src-base/org/junit/runner/JUnitCore.java" \
    "$t/src-base/org/junit/runner/CallerLoaderRunner.java" \
    "$t/src-base/sample/InitTarget.java" \
    "$t/src-base/sample/PreloadTarget.java" \
    "$t/src-base/sample/WarmupDummyTest.java" \
    "$t/src-base/sample/PassingBaseTest.java" \
    "$t/src-base/sample/FailingBaseTest.java" \
    "$t/src-base/sample/ShadowHelper.java" \
    "$t/src-base/sample/ShadowedTest.java" \
    "$t/src-base/sample/ArgsEchoMain.java"
run "$jdk/bin/jar" cf "$t/base.jar" -C "$t/base-cls" .

# Measure cold single-JVM baseline for the same runner + test.
cold_t0=$(now_ms)
run "$jdk/bin/java" -Xmx256m -XX:+UseParallelGC -XX:ParallelGCThreads=2 -XX:CICompilerCount=2 \
    -XX:-UsePerfData -XX:+DisableAttachMechanism -cp "$t/base.jar" \
    org.junit.runner.JUnitCore sample.ShadowedTest > "$t/cold.out"
cold_ms=$(( $(now_ms) - cold_t0 ))
grep -qx 'SHADOW=v1-base RES=v1-res' "$t/cold.out"

echo "[3/7] Checkpoint warmed JVM via mcj-nos checkpoint --wait-stdin"
echo 'junit-wrapper-v1' > "$t/key"
run "$nos" checkpoint "$t/img" \
    --wait-stdin "$t/ready" \
    --key-file "$t/key" \
    --timeout-ms 120000 -- \
    "$jdk/bin/java" -Xmx256m \
    -XX:+UseParallelGC -XX:ParallelGCThreads=2 -XX:CICompilerCount=2 \
    -XX:-UsePerfData -XX:+DisableAttachMechanism \
    -cp "$wrapper_jar:$t/base.jar" \
    McjNosJunitWrapper \
    --ready-file "$t/ready" \
    --ready-marker "MCJ_NOS_READY" \
    --preload-class sample.PreloadTarget \
    --init-class sample.InitTarget \
    --preload-class sample.ShadowHelper \
    --preload-class sample.ShadowedTest \
    --warmup-main org.junit.runner.WarmupMain \
    --warmup-arg warm1 \
    --warmup-arg warm2 \
    --warmup-junit sample.WarmupDummyTest \
    > "$t/ckpt.out"
grep -qx 'MCJ_NOS_READY' "$t/ckpt.out"
[[ -f "$t/ready" && $(stat -c %a "$t/img") == 700 ]]

echo "[4/7] Restore #1 (passing test) and Restore #2 (failing test)"
rest_t0=$(now_ms)
printf -- '--main org.junit.runner.JUnitCore -- sample.PassingBaseTest\n' \
    | restore "$t/img" --key-file "$t/key" > "$t/r1.out"
restore_ms=$(( $(now_ms) - rest_t0 ))
cat "$t/r1.out"
grep -qx 'PASS sample.PassingBaseTest#passesWithWarmState' "$t/r1.out"
grep -qx 'SUMMARY run=1 fail=0' "$t/r1.out"
grep -q '^WARM_STATE_OK ' "$t/r1.out"
! grep -q 'MCJ_NOS_READY' "$t/r1.out"

r2_rc=0
printf -- '--main org.junit.runner.JUnitCore -- sample.FailingBaseTest\n' \
    | restore "$t/img" --key-file "$t/key" > "$t/r2.out" || r2_rc=$?
[[ $r2_rc -eq 1 ]] || { echo "FAIL: expected exit 1 for failing test, got $r2_rc" >&2; exit 1; }
grep -qx 'FAIL sample.FailingBaseTest#failsIntentionally: intentional failure' "$t/r2.out"
grep -qx 'SUMMARY run=1 fail=1' "$t/r2.out"

echo "[5/7] Restore #3 (--overlay dir, JAR, and --reload-main with brand-new test class)"
mkdir -p "$t/src-new/sample" "$t/overlay-new"
cat > "$t/src-new/sample/BrandNewOverlayTest.java" <<'EOF'
package sample;

import org.junit.Test;
import org.junit.runner.WarmupState;

public final class BrandNewOverlayTest {
    @Test
    public void runsAgainstWarmedFramework() {
        if (!WarmupState.warmed) throw new AssertionError("base WarmupState not shared");
        if (Test.class.getClassLoader() == BrandNewOverlayTest.class.getClassLoader()) {
            throw new AssertionError("org.junit.Test should stay on parent ClassLoader");
        }
        System.out.println("BRAND_NEW_OK");
    }
}
EOF
run "$jdk/bin/javac" -J-XX:-UsePerfData --release 17 -cp "$t/base.jar" \
    -d "$t/overlay-new" "$t/src-new/sample/BrandNewOverlayTest.java"
run "$jdk/bin/jar" cf "$t/overlay-new.jar" -C "$t/overlay-new" .

printf -- '--main org.junit.runner.JUnitCore --overlay "%s" -- sample.BrandNewOverlayTest\n' "$t/overlay-new" \
    | restore "$t/img" --key-file "$t/key" > "$t/r3a.out"
grep -qx 'BRAND_NEW_OK' "$t/r3a.out"
grep -qx 'PASS sample.BrandNewOverlayTest#runsAgainstWarmedFramework' "$t/r3a.out"

printf -- '--main org.junit.runner.JUnitCore --overlay "%s" -- sample.BrandNewOverlayTest\n' "$t/overlay-new.jar" \
    | restore "$t/img" --key-file "$t/key" > "$t/r3b.out"
grep -qx 'BRAND_NEW_OK' "$t/r3b.out"
grep -qx 'PASS sample.BrandNewOverlayTest#runsAgainstWarmedFramework' "$t/r3b.out"

# Runner that uses 1-arg Class.forName(name) resolves overlay test via --reload-main.
printf -- '--main org.junit.runner.CallerLoaderRunner --reload-main --overlay "%s" -- sample.BrandNewOverlayTest\n' "$t/overlay-new" \
    | restore "$t/img" --key-file "$t/key" > "$t/r3c.out"
grep -qx 'BRAND_NEW_OK' "$t/r3c.out"
grep -qx 'PASS sample.BrandNewOverlayTest#runsAgainstWarmedFramework' "$t/r3c.out"

echo "[6/7] Restore #4 (--overlay shadowing older classes already on base -cp)"
# Baseline without overlay still sees v1-base.
printf -- '--main org.junit.runner.JUnitCore -- sample.ShadowedTest\n' \
    | restore "$t/img" --key-file "$t/key" > "$t/r4-base.out"
grep -qx 'SHADOW=v1-base RES=v1-res' "$t/r4-base.out"
grep -qx 'PASS sample.ShadowedTest#checksShadowedVersion' "$t/r4-base.out"

# Compile edited v2 classes + overlaid resource into overlay-shadow.
mkdir -p "$t/src-v2/sample" "$t/overlay-shadow/sample"
cat > "$t/src-v2/sample/ShadowHelper.java" <<'EOF'
package sample;

public final class ShadowHelper {
    public static String value() { return "v2-overlay"; }
}
EOF
cat > "$t/src-v2/sample/ShadowedTest.java" <<'EOF'
package sample;

import org.junit.Test;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;

public final class ShadowedTest {
    @Test
    public void checksShadowedVersion() throws Exception {
        String v = ShadowHelper.value();
        String res = "none";
        try (InputStream is = ShadowedTest.class.getResourceAsStream("/sample/config.txt")) {
            if (is != null) res = new String(is.readAllBytes(), StandardCharsets.UTF_8).trim();
        }
        if (Test.class.getClassLoader() == ShadowedTest.class.getClassLoader()) {
            throw new AssertionError("org.junit.Test must remain parent-first");
        }
        System.out.println("SHADOW=" + v + " RES=" + res);
        if (!"v2-overlay".equals(v)) throw new AssertionError("expected v2-overlay, got " + v);
        if (!"v2-res".equals(res)) throw new AssertionError("expected v2-res, got " + res);
    }
}
EOF
printf 'v2-res\n' > "$t/overlay-shadow/sample/config.txt"
run "$jdk/bin/javac" -J-XX:-UsePerfData --release 17 -cp "$t/base.jar" \
    -d "$t/overlay-shadow" \
    "$t/src-v2/sample/ShadowHelper.java" \
    "$t/src-v2/sample/ShadowedTest.java"

printf -- '--main org.junit.runner.JUnitCore --overlay "%s" -- sample.ShadowedTest\n' "$t/overlay-shadow" \
    | restore "$t/img" --key-file "$t/key" > "$t/r4-ov.out"
grep -qx 'SHADOW=v2-overlay RES=v2-res' "$t/r4-ov.out"
grep -qx 'PASS sample.ShadowedTest#checksShadowedVersion' "$t/r4-ov.out"

# Verify --parent-first-prefix keeps sample.ShadowHelper on base (v1-base).
r4pf_rc=0
printf -- '--main org.junit.runner.JUnitCore --overlay "%s" --parent-first-prefix sample.ShadowHelper -- sample.ShadowedTest\n' "$t/overlay-shadow" \
    | restore "$t/img" --key-file "$t/key" > "$t/r4-pf.out" || r4pf_rc=$?
[[ $r4pf_rc -eq 1 ]] || { echo "FAIL: expected exit 1 when ShadowHelper forced parent-first, got $r4pf_rc" >&2; exit 1; }
grep -qx 'SHADOW=v1-base RES=v2-res' "$t/r4-pf.out"

# Verify default parent-first org.junit.* can be overridden selectively with --child-first-prefix.
mkdir -p "$t/src-cf/org/junit" "$t/src-cf/sample" "$t/overlay-cf"
cat > "$t/src-cf/org/junit/ExtraHelper.java" <<'EOF'
package org.junit;

public final class ExtraHelper {
    public static String tag() { return "overlay-override"; }
}
EOF
cat > "$t/src-cf/sample/PrefixCheckTest.java" <<'EOF'
package sample;

import org.junit.ExtraHelper;
import org.junit.Test;

public final class PrefixCheckTest {
    @Test
    public void printsExtraTag() {
        System.out.println("EXTRA_TAG=" + ExtraHelper.tag());
    }
}
EOF
run "$jdk/bin/javac" -J-XX:-UsePerfData --release 17 -cp "$t/base.jar" \
    -d "$t/overlay-cf" \
    "$t/src-cf/org/junit/ExtraHelper.java" \
    "$t/src-cf/sample/PrefixCheckTest.java"

printf -- '--main org.junit.runner.JUnitCore --overlay "%s" -- sample.PrefixCheckTest\n' "$t/overlay-cf" \
    | restore "$t/img" --key-file "$t/key" > "$t/r4-cf-def.out"
grep -qx 'EXTRA_TAG=base-framework' "$t/r4-cf-def.out"

printf -- '--main org.junit.runner.JUnitCore --overlay "%s" --child-first-prefix org.junit.ExtraHelper -- sample.PrefixCheckTest\n' "$t/overlay-cf" \
    | restore "$t/img" --key-file "$t/key" > "$t/r4-cf-ovr.out"
grep -qx 'EXTRA_TAG=overlay-override' "$t/r4-cf-ovr.out"

echo "[7/7] Restore #5 (spaces, @argfile, newline-delimited, --prop, errors)"
# 5a. Single-line tokenized with spaces, quotes, escapes, and --prop
printf -- '--main sample.ArgsEchoMain --prop foo=bar\\ baz --prop "eq.prop=a=b=c" -- "hello world" '\''single quoted'\'' plain\n' \
    | restore "$t/img" --key-file "$t/key" > "$t/r5a.out"
grep -qx 'PROP_FOO=bar baz' "$t/r5a.out"
grep -qx 'PROP_EQ=a=b=c' "$t/r5a.out"
grep -qx 'ARGC=3' "$t/r5a.out"
grep -qx 'ARG\[0\]=hello world' "$t/r5a.out"
grep -qx 'ARG\[1\]=single quoted' "$t/r5a.out"
grep -qx 'ARG\[2\]=plain' "$t/r5a.out"

# 5b. @argfile pointing to an overlay directory whose path contains spaces
mkdir -p "$t/overlay with spaces"
cp -a "$t/overlay-new/." "$t/overlay with spaces/"
cat > "$t/req.args" <<EOF
--main org.junit.runner.JUnitCore
--overlay "$t/overlay with spaces"
--prop foo="from argfile"
--
sample.BrandNewOverlayTest
EOF
printf '@%s\n' "$t/req.args" \
    | restore "$t/img" --key-file "$t/key" > "$t/r5b.out"
grep -qx 'BRAND_NEW_OK' "$t/r5b.out"
grep -qx 'PASS sample.BrandNewOverlayTest#runsAgainstWarmedFramework' "$t/r5b.out"

# 5c. Raw newline-delimited stdin (unquoted spaces preserved verbatim)
printf '%s\n' --main sample.ArgsEchoMain --prop 'foo=line value' --prop 'eq.prop=x=y' -- 'arg with spaces' 'second arg' \
    | restore "$t/img" --key-file "$t/key" > "$t/r5c.out"
grep -qx 'PROP_FOO=line value' "$t/r5c.out"
grep -qx 'PROP_EQ=x=y' "$t/r5c.out"
grep -qx 'ARGC=2' "$t/r5c.out"
grep -qx 'ARG\[0\]=arg with spaces' "$t/r5c.out"
grep -qx 'ARG\[1\]=second arg' "$t/r5c.out"

# 5d. Uncaught exception -> non-zero exit + stack trace on stderr
r5d_rc=0
printf -- '--main sample.ArgsEchoMain -- THROW\n' \
    | restore "$t/img" --key-file "$t/key" > "$t/r5d.out" 2> "$t/r5d.err" || r5d_rc=$?
[[ $r5d_rc -ne 0 ]] || { echo "FAIL: uncaught exception unexpectedly exited 0" >&2; exit 1; }
grep -q 'IllegalStateException: uncaught boom' "$t/r5d.err"

# 5e. Invalid --main -> non-zero exit
r5e_rc=0
printf -- '--main sample.DoesNotExist\n' \
    | restore "$t/img" --key-file "$t/key" > "$t/r5e.out" 2> "$t/r5e.err" || r5e_rc=$?
[[ $r5e_rc -ne 0 ]] || { echo "FAIL: invalid --main unexpectedly exited 0" >&2; exit 1; }
grep -q 'ClassNotFoundException' "$t/r5e.err"

# 5f. Missing --main -> exit 2
r5f_rc=0
printf -- '--prop foo=bar\n' \
    | restore "$t/img" --key-file "$t/key" > "$t/r5f.out" 2> "$t/r5f.err" || r5f_rc=$?
[[ $r5f_rc -eq 2 ]] || { echo "FAIL: missing --main expected exit 2, got $r5f_rc" >&2; exit 1; }

echo "TIMING: cold=${cold_ms}ms restore=${restore_ms}ms"
echo "NOS_JUNIT_WRAPPER_TEST_PASS"
