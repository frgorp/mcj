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

echo "=== Test 5: Android Kotlin+Compose project check (memories, if present) ==="
if [[ -d "$ROOT_DIR/../memories/app/src/main" ]]; then
  "$MCJ" build "$ROOT_DIR/../memories" --check
  "$MCJ" build "$ROOT_DIR/../memories"
  if [[ -n "$DEXDUMP" && -f "$ROOT_DIR/../memories/app/build/mcj/debug/classes.dex" ]]; then
    "$DEXDUMP" -f "$ROOT_DIR/../memories/app/build/mcj/debug/classes.dex" >/dev/null
    echo "dexdump verified: memories/app/build/mcj/debug/classes.dex"
  fi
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

echo "=== Test 7: Native C++ Kotlin (.kt) -> .class (JVM -Xverify:all) + direct .dex ==="
mkdir -p "$TMP_DIR/t7"
"$MCJ" --no-android --stats -d "$TMP_DIR/t7" --dex "$TMP_DIR/t7/classes.dex" "$ROOT_DIR/tests/fixtures/KotlinCoreTest.kt"
OUT7="$(java -Xverify:all -cp "$TMP_DIR/t7" ktest.KotlinCoreTestKt)"
echo "JVM output: $OUT7"
[[ "$OUT7" == "KT_OK:42:15:55:ok:two:3:Point(x=10, y=32)" ]] || { echo "FAIL: unexpected Kotlin output: $OUT7"; exit 1; }
if [[ -n "$DEXDUMP" ]]; then
  "$DEXDUMP" -d "$TMP_DIR/t7/classes.dex" >/dev/null
  echo "dexdump verified: $TMP_DIR/t7/classes.dex"
fi

echo "=== ALL VALIDATION TESTS PASSED ==="
