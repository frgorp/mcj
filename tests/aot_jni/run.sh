#!/usr/bin/env bash
# tests/aot_jni/run.sh [--bench] [--jvm-only] [--require-ndk]
# Overrides: MCJ, MCJ_RUNTIME_DIR, JAVA17_HOME, ANDROID_HOME, ANDROID_NDK_HOME.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
export MCJ_RUNTIME_DIR=${MCJ_RUNTIME_DIR:-$root/src/native/runtime}
work=$(mktemp -d "${TMPDIR:-/tmp}/mcj-jni.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
export MCJ_CACHE_DIR=${MCJ_CACHE_DIR:-$work/cache}
export LD_LIBRARY_PATH=$work${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
bench=false
jvm_only=false
require_ndk=false
for arg in "$@"; do
    case "$arg" in
        --bench) bench=true ;;
        --jvm-only) jvm_only=true ;;
        --require-ndk) require_ndk=true ;;
        *) echo "Unknown option: $arg" >&2; exit 2 ;;
    esac
done

jdk=${JAVA17_HOME:-$HOME/.cache/mulingo-toolchain/jdk-17}
if [[ ! -x $jdk/bin/javac ]]; then
    jdk=${JAVA_HOME:-$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")}
fi
grep -q '^JAVA_VERSION="17\.' "$jdk/release" || { echo 'Set JAVA17_HOME to a JDK 17 installation' >&2; exit 1; }
includes=(-I"$jdk/include" -I"$jdk/include/linux")
abi=(-std=c++20 -Wall -Wextra -Werror -I"$MCJ_RUNTIME_DIR" -fsyntax-only "$here/abi.cpp")
if $jvm_only; then abi+=(-DHEADERS_ONLY); fi
"${CXX:-c++}" "${includes[@]}" "${abi[@]}"
echo 'JDK 17 JNI offsets OK'

sdk=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Android/Sdk}}
if [[ ! -d $sdk/ndk ]]; then sdk=$HOME/.cache/classicmaclauncher-sdk; fi
ndk=${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-$sdk/ndk/27.3.13750724}}
armcc=$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android26-clang++
if [[ -x $armcc ]]; then
    "$armcc" "${abi[@]}"
    echo "Android ARM64 JNI offsets OK ($ndk)"
elif $require_ndk; then
    echo "Missing Android ARM64 compiler: $armcc" >&2; exit 1
else
    echo 'SKIP Android ARM64 (set ANDROID_NDK_HOME for NDK r27d)' >&2
fi

"$jdk/bin/javac" -encoding UTF-8 --release 8 -d "$work/classes" -h "$work" "$here/Probe.java" "$here/Bench.java"
"${CC:-cc}" -std=c11 -O3 -Wall -Wextra -Werror -fPIC -shared -pthread -I"$work" "${includes[@]}" \
    "$here/probe.c" -o "$work/libprobe.so"
java=("$jdk/bin/java" -Djava.library.path="$work" -cp "$work/classes")
probe() {
    timeout 30s "$@" | tee "$work/out"
    grep -qx JNI_OK "$work/out"
}
echo 'OpenJDK 17'
probe "${java[@]}" -Xcheck:jni jni.Probe jvm
probe "${java[@]}" -Xcheck:jni jni.Probe jvm "$work/libprobe.so"
if $bench; then "${java[@]}" jni.Bench; fi
if $jvm_only; then exit 0; fi

# Native callbacks in primary input classes must survive method shaking.
aot=("$mcj" aot -O3 --shake-methods "$work/classes")
for gc in stw none; do
    echo "mcj aot -O3 --gc=$gc"
    "${aot[@]}" --gc="$gc" --main jni.Probe -o "$work/probe-$gc"
    probe "$work/probe-$gc" aot
    probe "$work/probe-$gc" aot "$work/libprobe.so"
    if $bench; then
        "${aot[@]}" --gc="$gc" --main jni.Bench -o "$work/bench-$gc"
        "$work/bench-$gc"
    fi
done

"$mcj" aot -O3 "$root/tests/fixtures/CoreTest.java" -o "$work/core"
nm "$work/core" > "$work/symbols"
if grep 'mcjc_jni_' "$work/symbols"; then echo 'JNI linked into CoreTest!' >&2; exit 1; fi
"$work/core" | grep -x 'CORE_OK:15:55:42:11'
if [[ -x $armcc ]]; then
    # mcj finds the latest SDK/ndk/*; select the same NDK we checked above.
    mkdir -p "$work/sdk/ndk"
    ln -s "$(realpath "$ndk")" "$work/sdk/ndk/$(basename "$ndk")"
    ANDROID_HOME="$work/sdk" "${aot[@]}" --target android-arm64 --main jni.Probe -o "$work/android"
    readelf -h "$work/android" | grep 'Machine:.*AArch64'
fi
echo 'JNI tests passed'
