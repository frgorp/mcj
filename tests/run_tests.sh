#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MCJ="${MCJ:-$ROOT_DIR/build/mcj}"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

DEXDUMP=""
if [[ -n "${ANDROID_HOME:-}" && -d "$ANDROID_HOME/build-tools" ]]; then
  BT="$(ls -1 "$ANDROID_HOME/build-tools" | sort -V | tail -n 1)"
  if [[ -x "$ANDROID_HOME/build-tools/$BT/dexdump" ]]; then
    DEXDUMP="$ANDROID_HOME/build-tools/$BT/dexdump"
  fi
fi

echo "=== Test 1: Core Java -> .class (JVM -Xverify:all) + direct .dex ==="
mkdir -p "$TMP_DIR/t1"
"$MCJ" --no-android --stats -d "$TMP_DIR/t1" --dex "$TMP_DIR/t1/classes.dex" "$ROOT_DIR/tests/fixtures/CoreTest.java"
OUT1="$(java -Xverify:all -cp "$TMP_DIR/t1" test.CoreTest)"
echo "JVM output: $OUT1"
[[ "$OUT1" == "CORE_OK:15:55:42:11" ]] || { echo "FAIL: unexpected output: $OUT1"; exit 1; }
if [[ -n "$DEXDUMP" ]]; then
  "$DEXDUMP" -f "$TMP_DIR/t1/classes.dex" >/dev/null
  echo "dexdump verified: $TMP_DIR/t1/classes.dex"
fi

echo "=== Test 2: OOP, Enums, Generics, Anon Classes, Lambdas -> .class + .dex ==="
mkdir -p "$TMP_DIR/t2"
"$MCJ" --no-android --stats -d "$TMP_DIR/t2" --dex "$TMP_DIR/t2/classes.dex" "$ROOT_DIR/tests/fixtures/OopAndLambdaTest.java"
OUT2="$(java -Xverify:all -cp "$TMP_DIR/t2" test.OopAndLambdaTest)"
echo "JVM output: $OUT2"
[[ "$OUT2" == "OOP_OK:Hi Android!|Hi:DEX!|321|15" ]] || { echo "FAIL: unexpected output: $OUT2"; exit 1; }
if [[ -n "$DEXDUMP" ]]; then
  "$DEXDUMP" -f "$TMP_DIR/t2/classes.dex" >/dev/null
  echo "dexdump verified: $TMP_DIR/t2/classes.dex"
fi

echo "=== Test 3: Android SDK Activity + Listeners -> .class + .dex ==="
if [[ -n "${ANDROID_HOME:-}" && -d "$ANDROID_HOME/platforms" ]]; then
  mkdir -p "$TMP_DIR/t3"
  "$MCJ" --stats -d "$TMP_DIR/t3" --dex "$TMP_DIR/t3/classes.dex" "$ROOT_DIR/tests/fixtures/SampleAndroidActivity.java"
  javap -cp "$TMP_DIR/t3" com.example.androidtest.SampleAndroidActivity >/dev/null
  if [[ -n "$DEXDUMP" ]]; then
    "$DEXDUMP" -f "$TMP_DIR/t3/classes.dex" >/dev/null
    echo "dexdump verified: $TMP_DIR/t3/classes.dex"
  fi
else
  echo "SKIP: ANDROID_HOME not set"
fi

echo "=== Test 4: Standalone mcj dex (.class -> .dex) ==="
"$MCJ" dex --stats "$TMP_DIR/t1" "$TMP_DIR/t2" -o "$TMP_DIR/merged.dex"
if [[ -n "$DEXDUMP" ]]; then
  "$DEXDUMP" -f "$TMP_DIR/merged.dex" >/dev/null
  echo "dexdump verified: $TMP_DIR/merged.dex"
fi

echo "=== Test 5: Standalone Gradle-free Android build, lint & test (memories, if present) ==="
if [[ -d "$ROOT_DIR/../memories/app/src/main" ]]; then
  "$MCJ" lint "$ROOT_DIR/../memories"
  "$MCJ" build "$ROOT_DIR/../memories" --check
  "$MCJ" build "$ROOT_DIR/../memories"
  if [[ -n "$DEXDUMP" && -f "$ROOT_DIR/../memories/app/build/mcj/debug/classes.dex" ]]; then
    "$DEXDUMP" -f "$ROOT_DIR/../memories/app/build/mcj/debug/classes.dex" >/dev/null
    echo "dexdump verified: memories/app/build/mcj/debug/classes.dex"
  fi
  "$MCJ" test "$ROOT_DIR/../memories" --filter ModelContractTest
else
  echo "SKIP: sibling memories repo not present"
fi

echo "=== Test 6: Drop-in mcj-jdk JAVA_HOME packaging & strict javac shim ==="
bash "$ROOT_DIR/scripts/package-jdk.sh" --skip-build --out "$TMP_DIR/mcj-jdk" >/dev/null
(
  # shellcheck disable=SC1091
  source "$TMP_DIR/mcj-jdk/env.sh"
  mkdir -p "$TMP_DIR/t6"
  MCJ_STRICT=1 javac -d "$TMP_DIR/t6" "$ROOT_DIR/tests/fixtures/CoreTest.java"
  OUT6="$(java -Xverify:all -cp "$TMP_DIR/t6" test.CoreTest)"
  [[ "$OUT6" == "CORE_OK:15:55:42:11" ]] || { echo "FAIL: mcj-jdk javac shim output: $OUT6"; exit 1; }
  mcj-d8 --output "$TMP_DIR/t6-dex" "$TMP_DIR/t6"
  if [[ -n "$DEXDUMP" ]]; then
    "$DEXDUMP" -f "$TMP_DIR/t6-dex/classes.dex" >/dev/null
  fi
)
echo "mcj-jdk drop-in verified!"

echo "=== Test 7: Kotlin K2 (.kt) -> .class (JVM -Xverify:all) + direct .dex ==="
mkdir -p "$TMP_DIR/t7"
"$MCJ" --no-android --stats -d "$TMP_DIR/t7" --dex "$TMP_DIR/t7/classes.dex" "$ROOT_DIR/tests/fixtures/KotlinCoreTest.kt"
KT_STDLIB=""
for d in "${MCJ_CACHE_DIR:-$HOME/.cache/mcj}/maven" "$HOME/.gradle/caches" "$HOME/.m2/repository"; do
  [[ -d "$d" ]] || continue
  KT_STDLIB="$(find "$d" -name 'kotlin-stdlib-2.0.21.jar' 2>/dev/null | head -n 1 || true)"
  [[ -n "$KT_STDLIB" ]] && break
done
if [[ -z "$KT_STDLIB" ]]; then
  for d in "${MCJ_CACHE_DIR:-$HOME/.cache/mcj}/maven" "$HOME/.gradle/caches" "$HOME/.m2/repository"; do
    [[ -d "$d" ]] || continue
    KT_STDLIB="$(find "$d" -name 'kotlin-stdlib-2.*.jar' ! -name '*-sources.jar' ! -name '*-javadoc.jar' 2>/dev/null | sort -V | tail -n 1 || true)"
    [[ -n "$KT_STDLIB" ]] && break
  done
fi
OUT7="$(java -Xverify:all -cp "$TMP_DIR/t7${KT_STDLIB:+:$KT_STDLIB}" ktest.KotlinCoreTestKt)"
echo "JVM output: $OUT7"
[[ "$OUT7" == "KT_OK:42:15:55:ok:two:3:Point(x=10, y=32)" ]] || { echo "FAIL: unexpected Kotlin output: $OUT7"; exit 1; }
if [[ -n "$DEXDUMP" ]]; then
  "$DEXDUMP" -d "$TMP_DIR/t7/classes.dex" >/dev/null
  echo "dexdump verified: $TMP_DIR/t7/classes.dex"
fi

echo "=== Test 8: AOT Native Compilation (Java, OOP/Lambdas, Kotlin -> Linux ELF & Android ARM64) ==="
mkdir -p "$TMP_DIR/t8"
"$MCJ" aot --stats "$ROOT_DIR/tests/fixtures/CoreTest.java" -o "$TMP_DIR/t8/core_native"
OUT8A="$("$TMP_DIR/t8/core_native")"
echo "Native CoreTest output: $OUT8A"
[[ "$OUT8A" == "CORE_OK:15:55:42:11" ]] || { echo "FAIL: native CoreTest output: $OUT8A"; exit 1; }

"$MCJ" aot --stats "$ROOT_DIR/tests/fixtures/OopAndLambdaTest.java" -o "$TMP_DIR/t8/oop_native"
OUT8B="$("$TMP_DIR/t8/oop_native")"
echo "Native OopAndLambdaTest output: $OUT8B"
[[ "$OUT8B" == "OOP_OK:Hi Android!|Hi:DEX!|321|15" ]] || { echo "FAIL: native OopAndLambdaTest output: $OUT8B"; exit 1; }

"$MCJ" aot --stats "$ROOT_DIR/tests/fixtures/KotlinCoreTest.kt" -o "$TMP_DIR/t8/kt_native"
OUT8C="$("$TMP_DIR/t8/kt_native")"
echo "Native KotlinCoreTest output: $OUT8C"
[[ "$OUT8C" == "KT_OK:42:15:55:ok:two:3:Point(x=10, y=32)" ]] || { echo "FAIL: native KotlinCoreTest output: $OUT8C"; exit 1; }

# Bytecode-only .class directory -> native binary (like ART dex2oat)
"$MCJ" aot "$TMP_DIR/t1" -o "$TMP_DIR/t8/core_from_cls"
OUT8D="$("$TMP_DIR/t8/core_from_cls")"
[[ "$OUT8D" == "CORE_OK:15:55:42:11" ]] || { echo "FAIL: native from .class output: $OUT8D"; exit 1; }

# Single-command --native CLI flag
"$MCJ" --no-android --native "$TMP_DIR/t8/core_flag" "$ROOT_DIR/tests/fixtures/CoreTest.java"
OUT8E="$("$TMP_DIR/t8/core_flag")"
[[ "$OUT8E" == "CORE_OK:15:55:42:11" ]] || { echo "FAIL: --native flag output: $OUT8E"; exit 1; }

# Cross-compile to Android ARM64 ELF & .so (when NDK is present)
if [[ -n "${ANDROID_HOME:-}" && -d "$ANDROID_HOME/ndk" ]]; then
  "$MCJ" aot --stats --target android-arm64 "$ROOT_DIR/tests/fixtures/CoreTest.java" -o "$TMP_DIR/t8/core_arm64"
  FILE_ELF="$(file "$TMP_DIR/t8/core_arm64")"
  [[ "$FILE_ELF" == *"ARM aarch64"* ]] || { echo "FAIL: expected ARM aarch64 ELF, got: $FILE_ELF"; exit 1; }
  "$MCJ" aot --stats --target android-arm64 --shared "$ROOT_DIR/tests/fixtures/CoreTest.java" -o "$TMP_DIR/t8/libcore_arm64.so"
  FILE_SO="$(file "$TMP_DIR/t8/libcore_arm64.so")"
  [[ "$FILE_SO" == *"shared object, ARM aarch64"* ]] || { echo "FAIL: expected ARM aarch64 .so, got: $FILE_SO"; exit 1; }
  SYMS_SO="$(readelf -Ws "$TMP_DIR/t8/libcore_arm64.so")"
  [[ "$SYMS_SO" == *"mcj_aot_main"* ]] || { echo "FAIL: missing mcj_aot_main export"; exit 1; }
  echo "Android ARM64 ELF & .so verified!"
fi

echo "=== ALL VALIDATION TESTS PASSED ==="
