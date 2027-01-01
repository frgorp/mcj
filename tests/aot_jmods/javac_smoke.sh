#!/usr/bin/env bash
# Smoke test: AOT-compile plain OpenJDK javac (com.sun.tools.javac.Main) via --jdk-home
# and verify bit-exact .class SHA-256 parity against the host JDK's javac.
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
export MCJ_RUNTIME_DIR=${MCJ_RUNTIME_DIR:-$root/src/native/runtime}

jdk=""
for cand in "${JDK_HOME:-}" "${JAVA_HOME:-}" \
            "/usr/lib/jvm/java-23-openjdk-amd64" \
            "/usr/lib/jvm/java-24-openjdk-amd64" \
            "/usr/lib/jvm/java-25-openjdk-amd64"; do
    if [[ -n "$cand" && -f "$cand/jmods/jdk.compiler.jmod" && -x "$cand/bin/javac" ]]; then
        ver=$(env -u _JAVA_OPTIONS -u JAVA_TOOL_OPTIONS "$cand/bin/javac" -version 2>&1 || true)
        major=$(printf '%s\n' "$ver" | sed -nE 's/^javac ([0-9]+).*/\1/p' | head -n1)
        if [[ -n "$major" && "$major" -ge 23 ]]; then
            jdk="$cand"
            break
        fi
    fi
done

if [[ -z "$jdk" ]]; then
    echo "SKIP: javac_smoke (requires JDK 23+ with jmods/jdk.compiler.jmod; set JDK_HOME)"
    exit 0
fi

t=$(mktemp -d "${TMPDIR:-/tmp}/mcj-javac-smoke.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export MCJ_CACHE_DIR="${MCJ_CACHE_DIR:-$t/cache}"
mkdir -p "$t"/{wrap,out_aot,out_jdk,out_aot_oop,out_jdk_oop,out_aot_r17,out_jdk_r17}

jc=(env -u _JAVA_OPTIONS -u JAVA_TOOL_OPTIONS "$jdk/bin/javac")
jr=(env -u _JAVA_OPTIONS -u JAVA_TOOL_OPTIONS "$jdk/bin/jar")

cat >"$t/wrap/JavacWrap.java" <<'JAVA'
public class JavacWrap {
    public static void main(String[] args) {
        System.exit(com.sun.tools.javac.Main.compile(args));
    }
}
JAVA
"${jc[@]}" --release 17 -d "$t/wrap" "$t/wrap/JavacWrap.java"
"${jr[@]}" cf "$t/wrap.jar" -C "$t/wrap" JavacWrap.class

nice -n19 "$mcj" aot --jdk-home "$jdk" --no-android --no-bake-plugins \
    --release-version "$major" --gc=stw -O1 -j"${MCJ_JOBS:-4}" --main JavacWrap \
    --keep com.sun.tools.javac.resources.compiler \
    --keep com.sun.tools.javac.resources.javac \
    --keep com.sun.tools.javac.resources.launcher \
    --keep com.sun.tools.javac.resources.ct \
    --keep com.sun.tools.javac.resources.version \
    --keep com.sun.tools.javac.platform.JDKPlatformProvider \
    "$t/wrap.jar" -o "$t/javac_aot"

check_parity() {
    local label=$1 aot_dir=$2 jdk_dir=$3
    shift 3
    JAVA_HOME="$jdk" "$t/javac_aot" "$@" -d "$aot_dir"
    "${jc[@]}" "$@" -d "$jdk_dir"
    local aot_sum jdk_sum
    aot_sum=$(cd "$aot_dir" && find . -name '*.class' | sort | xargs sha256sum)
    jdk_sum=$(cd "$jdk_dir" && find . -name '*.class' | sort | xargs sha256sum)
    if [[ -z "$jdk_sum" || "$aot_sum" != "$jdk_sum" ]]; then
        echo "FAIL: $label SHA-256 mismatch" >&2
        diff -u <(printf '%s\n' "$jdk_sum") <(printf '%s\n' "$aot_sum") >&2 || true
        exit 1
    fi
    echo "PASS: $label bit-exact SHA-256"
}

ver_aot=$(JAVA_HOME="$jdk" "$t/javac_aot" -version 2>&1)
ver_jdk=$("${jc[@]}" -version 2>&1)
[[ "$ver_aot" == "$ver_jdk" ]] || { echo "FAIL: -version mismatch ($ver_aot vs $ver_jdk)" >&2; exit 1; }

check_parity "CoreTest" "$t/out_aot" "$t/out_jdk" "$root/tests/fixtures/CoreTest.java"
check_parity "OopAndLambdaTest" "$t/out_aot_oop" "$t/out_jdk_oop" "$root/tests/fixtures/OopAndLambdaTest.java"
check_parity "CoreTest --release 17" "$t/out_aot_r17" "$t/out_jdk_r17" --release 17 "$root/tests/fixtures/CoreTest.java"

printf 'public class Bad { int x = ; }\n' >"$t/Bad.java"
if JAVA_HOME="$jdk" "$t/javac_aot" -d "$t/out_aot" "$t/Bad.java" >"$t/bad.out" 2>&1; then
    echo "FAIL: invalid source compiled successfully" >&2
    exit 1
fi
grep -q "error:" "$t/bad.out" || { cat "$t/bad.out" >&2; exit 1; }
echo "PASS: javac_smoke ($ver_aot)"
