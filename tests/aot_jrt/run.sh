#!/usr/bin/env bash
# Regression test for FR-25: URLClassLoader + jrt:/ FileSystem backed by jmods/*.jmod.
# Skips cleanly if no JDK with jmods/ is available.
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}

jdk=""
for cand in "${JDK_HOME:-}" "${JAVA_HOME:-}" "$HOME/.cache/mulingo-toolchain/jdk-17"; do
    if [ -n "$cand" ] && [ -d "$cand/jmods" ] && [ -f "$cand/lib/jrt-fs.jar" ]; then
        jdk="$cand"
        break
    fi
done
if [ -z "$jdk" ]; then
    echo "SKIP: no JDK with jmods/ and lib/jrt-fs.jar found"
    exit 0
fi

javac_bin="$jdk/bin/javac"
java_bin="$jdk/bin/java"
if [ ! -x "$javac_bin" ]; then
    javac_bin=$(command -v javac)
    java_bin=$(command -v java)
fi

t=$(mktemp -d "${TMPDIR:-/tmp}/mcj-aot-jrt.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export MCJ_CACHE_DIR="$t/cache"
mkdir -p "$t/cls" "$t/no-jmods/lib"
touch "$t/no-jmods/lib/jrt-fs.jar"

"$javac_bin" -d "$t/cls" "$root/tests/aot_jrt/JrtFsTest.java"

# Reference JVM run (skip arg 2 since HotSpot's jrt-fs.jar throws ProviderNotFound/Error differently)
ref_out=$("$java_bin" -cp "$t/cls" JrtFsTest "$jdk")
echo "JVM: $ref_out"

for gc in stw none; do
    bin="$t/jrt_test_$gc"
    nice -n19 "$mcj" aot "$t/cls" --main JrtFsTest --gc="$gc" -O1 -o "$bin" >/dev/null
    aot_out=$("$bin" "$jdk" "$t/no-jmods")
    echo "AOT ($gc): $aot_out"
    if [ "$aot_out" != "$ref_out" ]; then
        echo "FAIL: mismatch ($gc): got '$aot_out', expected '$ref_out'" >&2
        exit 1
    fi
done

echo "PASS: tests/aot_jrt (jdk=$jdk)"
