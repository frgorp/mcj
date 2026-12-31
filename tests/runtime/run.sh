#!/usr/bin/env bash
# Regression tests for mcj AOT runtime (FR-24: List.subList().clear()).
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
t=$(mktemp -d "${TMPDIR:-/tmp}/mcj-rt-test.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export MCJ_CACHE_DIR="${MCJ_CACHE_DIR:-$t/cache}"

src="$root/tests/runtime/SubListClearTest.java"
java_bin="${JAVA_HOME:+$JAVA_HOME/bin/java}"
if [[ -z "$java_bin" || ! -x "$java_bin" ]]; then
  java_bin=$(command -v java || true)
fi

if [[ -n "$java_bin" ]]; then
  ref=$("$java_bin" "$src")
  [[ "$ref" == "SUBLIST_CLEAR_OK" ]] || { echo "FAIL (JVM ref): $ref"; exit 1; }
  echo "JVM ref: $ref"
fi

for gc in stw none; do
  bin="$t/sublist_$gc"
  "$mcj" aot --no-android --gc="$gc" -O1 "$src" -o "$bin"
  out=$("$bin")
  [[ "$out" == "SUBLIST_CLEAR_OK" ]] || { echo "FAIL (--gc=$gc): $out"; exit 1; }
  echo "AOT --gc=$gc: $out"
done
