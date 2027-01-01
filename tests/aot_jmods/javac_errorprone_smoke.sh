#!/usr/bin/env bash
# Smoke test: AOT-compile OpenJDK javac sealed with Error Prone + NullAway
# (and optionally a third-party Error Prone plugin JAR) via --jdk-home and
# --seal-plugins, then verify:
#   1. Clean @NullMarked fixture matches host JDK javac exit 0 and bit-exact .class SHA-256
#      (including -J--add-exports=... forwarding/stripping).
#   2. Buggy @NullMarked fixture matches host JDK javac exit code and reports both
#      [SelfEquals] (Error Prone) and [NullAway] diagnostics.
#   3. An unsealed plugin JAR passed on -processorpath is rejected with a clear diagnostic.
#
# Skips cleanly (exit 0) when JDK 23+ (with jmods/jdk.compiler.jmod) or the
# Error Prone / NullAway JARs are absent. Override paths via env vars:
#   JDK_HOME, JAVA_HOME, EP_JAR, NULLAWAY_JAR, EP_PLUGIN_JAR (optional),
#   MCJ, MCJ_JOBS, MCJ_CACHE_DIR, JAVAC_EP_BIN (optional prebuilt binary).
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
export MCJ_RUNTIME_DIR=${MCJ_RUNTIME_DIR:-$root/src/native/runtime}

jdk=""
major=""
for cand in "${JDK_HOME:-}" "${JAVA_HOME:-}" \
            "/usr/lib/jvm/java-23-openjdk-amd64" \
            "/usr/lib/jvm/java-24-openjdk-amd64" \
            "/usr/lib/jvm/java-25-openjdk-amd64"; do
    if [[ -n "$cand" && -f "$cand/jmods/jdk.compiler.jmod" && -x "$cand/bin/javac" ]]; then
        ver=$(env -u _JAVA_OPTIONS -u JAVA_TOOL_OPTIONS "$cand/bin/javac" -version 2>&1 || true)
        m=$(printf '%s\n' "$ver" | sed -nE 's/^javac ([0-9]+).*/\1/p' | head -n1)
        if [[ -n "$m" && "$m" -ge 23 ]]; then
            jdk="$cand"
            major="$m"
            break
        fi
    fi
done

if [[ -z "$jdk" ]]; then
    echo "SKIP: javac_errorprone_smoke (requires JDK 23+ with jmods/jdk.compiler.jmod; set JDK_HOME)"
    exit 0
fi

ep_jar="${EP_JAR:-}"
na_jar="${NULLAWAY_JAR:-}"
if [[ -z "$ep_jar" || ! -f "$ep_jar" ]]; then
    echo "SKIP: javac_errorprone_smoke (requires EP_JAR pointing to error_prone_core.jar)"
    exit 0
fi
if [[ -z "$na_jar" || ! -f "$na_jar" ]]; then
    echo "SKIP: javac_errorprone_smoke (requires NULLAWAY_JAR pointing to nullaway.jar)"
    exit 0
fi

plugin_jars=("$ep_jar" "$na_jar")
if [[ -n "${EP_PLUGIN_JAR:-}" && -f "${EP_PLUGIN_JAR}" ]]; then
    plugin_jars+=("${EP_PLUGIN_JAR}")
fi

t=$(mktemp -d "${TMPDIR:-/tmp}/mcj-javac-ep-smoke.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export MCJ_CACHE_DIR="${MCJ_CACHE_DIR:-$t/cache}"
mkdir -p "$t"/{wrap,ann/org/jspecify/annotations,ann_cls,src,out_jdk_clean,out_aot_clean,out_jdk_bug,out_aot_bug,unsealed_src,unsealed_cls/META-INF/services,out_unsealed}

jc=(env -u _JAVA_OPTIONS -u JAVA_TOOL_OPTIONS "$jdk/bin/javac")
jr=(env -u _JAVA_OPTIONS -u JAVA_TOOL_OPTIONS "$jdk/bin/jar")

cat >"$t/ann/org/jspecify/annotations/NullMarked.java" <<'JAVA'
package org.jspecify.annotations;
import java.lang.annotation.*;
@Documented
@Target({ElementType.MODULE, ElementType.PACKAGE, ElementType.TYPE, ElementType.METHOD, ElementType.CONSTRUCTOR})
@Retention(RetentionPolicy.CLASS)
public @interface NullMarked {}
JAVA
"${jc[@]}" --release 17 -d "$t/ann_cls" "$t/ann/org/jspecify/annotations/NullMarked.java"
"${jr[@]}" cf "$t/ann.jar" -C "$t/ann_cls" .

cat >"$t/src/Clean.java" <<'JAVA'
package smoke;
import org.jspecify.annotations.NullMarked;
@NullMarked
public class Clean {
    public static String greet(String name) {
        return "hi " + name;
    }
}
JAVA

cat >"$t/src/Buggy.java" <<'JAVA'
package smoke;
import org.jspecify.annotations.NullMarked;
@NullMarked
public class Buggy {
    public static boolean self(String s) {
        return s.equals(s);
    }
    public static String badNull() {
        return null;
    }
}
JAVA

bin="${JAVAC_EP_BIN:-}"
if [[ -z "$bin" || ! -x "$bin" ]]; then
    cat >"$t/wrap/JavacWrap.java" <<'JAVA'
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
public class JavacWrap {
    private static void syncJavaVersionFromHome() {
        String jh = System.getProperty("java.home");
        if (jh == null || jh.isEmpty()) return;
        Path rel = Path.of(jh, "release");
        if (!Files.isRegularFile(rel)) return;
        try {
            for (String line : Files.readAllLines(rel)) {
                if (line.startsWith("JAVA_VERSION=")) {
                    String v = line.substring("JAVA_VERSION=".length()).trim();
                    if (v.length() >= 2 && v.startsWith("\"") && v.endsWith("\"")) {
                        v = v.substring(1, v.length() - 1);
                    }
                    if (!v.isEmpty()) {
                        System.setProperty("java.version", v);
                        int dot = v.indexOf('.');
                        System.setProperty("java.specification.version", dot > 0 ? v.substring(0, dot) : v);
                    }
                    break;
                }
            }
        } catch (Exception ignored) {
        }
    }
    public static void main(String[] args) {
        if (System.getProperty("native.encoding") == null) System.setProperty("native.encoding", "UTF-8");
        syncJavaVersionFromHome();
        ArrayList<String> out = new ArrayList<>(args.length);
        for (String a : args) {
            if (a.startsWith("-J-D")) {
                int eq = a.indexOf('=', 4);
                if (eq > 4) System.setProperty(a.substring(4, eq), a.substring(eq + 1));
                continue;
            }
            if (a.startsWith("-J")) continue;
            out.add(a);
        }
        System.exit(com.sun.tools.javac.Main.compile(out.toArray(new String[0])));
    }
}
JAVA
    "${jc[@]}" --release 17 -d "$t/wrap" "$t/wrap/JavacWrap.java"
    "${jr[@]}" cf "$t/wrap.jar" -C "$t/wrap" JavacWrap.class

    seal_flags=()
    for pj in "${plugin_jars[@]}"; do
        seal_flags+=(--seal-plugins "$pj")
    done

    bin="$t/javac_ep_aot"
    nice -n19 "$mcj" aot --jdk-home "$jdk" --no-android \
        --release-version "$major" --gc=stw -O1 -j"${MCJ_JOBS:-4}" --main JavacWrap \
        --keep com.sun.tools.javac.resources.compiler \
        --keep com.sun.tools.javac.resources.javac \
        --keep com.sun.tools.javac.resources.launcher \
        --keep com.sun.tools.javac.resources.ct \
        --keep com.sun.tools.javac.resources.version \
        --keep com.sun.tools.javac.platform.JDKPlatformProvider \
        --keep com.sun.tools.javac.api.JavacTrees \
        --keep com.sun.tools.javac.parser.UnicodeReader \
        --keep com.github.benmanes.caffeine.cache.PS \
        --keep com.github.benmanes.caffeine.cache.PSMS \
        --keep com.github.benmanes.caffeine.cache.SS \
        --keep com.github.benmanes.caffeine.cache.SSMS \
        --keep com.github.benmanes.caffeine.cache.FS \
        --keep com.github.benmanes.caffeine.cache.FSMS \
        --keep com.github.benmanes.caffeine.cache.WS \
        --keep com.github.benmanes.caffeine.cache.WSMS \
        "${seal_flags[@]}" \
        "$t/wrap.jar" -o "$bin"
fi

pp=$(IFS=:; echo "${plugin_jars[*]}")
ep_flags=(
    -J--add-exports=jdk.compiler/com.sun.tools.javac.api=ALL-UNNAMED
    -J--add-exports=jdk.compiler/com.sun.tools.javac.file=ALL-UNNAMED
    -J--add-exports=jdk.compiler/com.sun.tools.javac.main=ALL-UNNAMED
    -J--add-exports=jdk.compiler/com.sun.tools.javac.model=ALL-UNNAMED
    -J--add-exports=jdk.compiler/com.sun.tools.javac.parser=ALL-UNNAMED
    -J--add-exports=jdk.compiler/com.sun.tools.javac.processing=ALL-UNNAMED
    -J--add-exports=jdk.compiler/com.sun.tools.javac.tree=ALL-UNNAMED
    -J--add-exports=jdk.compiler/com.sun.tools.javac.util=ALL-UNNAMED
    -J--add-opens=jdk.compiler/com.sun.tools.javac.code=ALL-UNNAMED
    -J--add-opens=jdk.compiler/com.sun.tools.javac.comp=ALL-UNNAMED
    -XDcompilePolicy=simple
    --should-stop=ifError=FLOW
    -cp "$t/ann.jar"
    -processorpath "$pp"
    "-Xplugin:ErrorProne -XepOpt:NullAway:OnlyNullMarked -Xep:NullAway:ERROR"
)

# 1. Clean fixture: exit 0 + bit-exact .class SHA-256
if ! "${jc[@]}" "${ep_flags[@]}" -d "$t/out_jdk_clean" "$t/src/Clean.java" >"$t/jdk_clean.out" 2>&1; then
    echo "FAIL: JDK Clean.java failed:" >&2; cat "$t/jdk_clean.out" >&2; exit 1
fi
if ! JAVA_HOME="$jdk" "$bin" --mcj-gc-arena=256M "${ep_flags[@]}" -d "$t/out_aot_clean" "$t/src/Clean.java" >"$t/aot_clean.out" 2>&1; then
    echo "FAIL: AOT Clean.java failed:" >&2; cat "$t/aot_clean.out" >&2; exit 1
fi
jdk_sum=$(cd "$t/out_jdk_clean" && find . -name '*.class' | sort | xargs sha256sum)
aot_sum=$(cd "$t/out_aot_clean" && find . -name '*.class' | sort | xargs sha256sum)
if [[ -z "$jdk_sum" || "$aot_sum" != "$jdk_sum" ]]; then
    echo "FAIL: Clean.java SHA-256 mismatch" >&2
    diff -u <(printf '%s\n' "$jdk_sum") <(printf '%s\n' "$aot_sum") >&2 || true
    exit 1
fi
echo "PASS: Clean.java bit-exact SHA-256 (${#plugin_jars[@]} sealed plugin JARs)"

# 2. Buggy fixture: matching non-zero exit + [SelfEquals] & [NullAway] diagnostics
set +e
"${jc[@]}" "${ep_flags[@]}" -d "$t/out_jdk_bug" "$t/src/Buggy.java" >"$t/jdk_bug.out" 2>&1
rc_jdk=$?
JAVA_HOME="$jdk" "$bin" --mcj-gc-arena=256M "${ep_flags[@]}" -d "$t/out_aot_bug" "$t/src/Buggy.java" >"$t/aot_bug.out" 2>&1
rc_aot=$?
set -e
if [[ "$rc_jdk" -eq 0 || "$rc_aot" -ne "$rc_jdk" ]]; then
    echo "FAIL: Buggy.java exit mismatch (jdk=$rc_jdk, aot=$rc_aot)" >&2
    cat "$t/aot_bug.out" >&2
    exit 1
fi
for pat in '\[SelfEquals\]' '\[NullAway\]'; do
    grep -q "$pat" "$t/jdk_bug.out" || { echo "FAIL: JDK output missing $pat" >&2; cat "$t/jdk_bug.out" >&2; exit 1; }
    grep -q "$pat" "$t/aot_bug.out" || { echo "FAIL: AOT output missing $pat" >&2; cat "$t/aot_bug.out" >&2; exit 1; }
done
if ! diff -u "$t/jdk_bug.out" "$t/aot_bug.out" >"$t/bug.diff"; then
    echo "NOTE: Buggy.java diagnostic wording diff (both reported SelfEquals + NullAway):"
    head -n 40 "$t/bug.diff"
fi
echo "PASS: Buggy.java diagnostics + exit code ($rc_aot)"

# 3. Unsealed plugin JAR passed on -processorpath is refused cleanly
cat >"$t/unsealed_src/UnsealedPlugin.java" <<'JAVA'
import com.sun.source.util.JavacTask;
import com.sun.source.util.Plugin;
public class UnsealedPlugin implements Plugin {
    public String getName() { return "UnsealedPlugin"; }
    public void init(JavacTask task, String... args) {}
}
JAVA
"${jc[@]}" --release 17 -d "$t/unsealed_cls" "$t/unsealed_src/UnsealedPlugin.java"
printf 'UnsealedPlugin\n' >"$t/unsealed_cls/META-INF/services/com.sun.source.util.Plugin"
"${jr[@]}" cf "$t/unsealed.jar" -C "$t/unsealed_cls" .

set +e
JAVA_HOME="$jdk" "$bin" --mcj-gc-arena=256M \
    -cp "$t/ann.jar" -processorpath "$t/unsealed.jar" -Xplugin:UnsealedPlugin \
    -d "$t/out_unsealed" "$t/src/Clean.java" >"$t/unsealed.out" 2>&1
rc_uns=$?
set -e
if [[ "$rc_uns" -eq 0 ]]; then
    echo "FAIL: unsealed plugin unexpectedly succeeded" >&2
    exit 1
fi
if ! grep -qiE 'seal-plugins|unsealed|plug-in not found|ServiceConfigurationError|ClassNotFoundException' "$t/unsealed.out"; then
    echo "FAIL: unsealed plugin diagnostic unclear:" >&2
    cat "$t/unsealed.out" >&2
    exit 1
fi
echo "PASS: unsealed plugin refused (rc=$rc_uns)"
echo "PASS: javac_errorprone_smoke"
