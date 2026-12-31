#!/usr/bin/env bash
# Regression tests for mcj AOT runtime.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
t=$(mktemp -d "${TMPDIR:-/tmp}/mcj-rt-test.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export MCJ_CACHE_DIR="${MCJ_CACHE_DIR:-$t/cache}"

java_bin="${JAVA_HOME:+$JAVA_HOME/bin/java}"
if [[ -z "$java_bin" || ! -x "$java_bin" ]]; then
  java_bin=$(command -v java || true)
fi

run_case() {
  local name=$1
  local expected=$2
  local src="$root/tests/runtime/${name}.java"

  if [[ -n "$java_bin" ]]; then
    local ref
    ref=$("$java_bin" "$src")
    [[ "$ref" == "$expected" ]] || { echo "FAIL ($name JVM ref): $ref"; exit 1; }
    echo "$name JVM ref: $ref"
  fi

  for gc in stw none; do
    local bin="$t/${name}_${gc}"
    "$mcj" aot --no-android --gc="$gc" -O1 "$src" -o "$bin"
    local out
    out=$("$bin")
    [[ "$out" == "$expected" ]] || { echo "FAIL ($name --gc=$gc): $out"; exit 1; }
    echo "$name AOT --gc=$gc: $out"
  done
}

run_case SubListClearTest SUBLIST_CLEAR_OK
run_case TreeMapIterRemoveTest TREEMAP_ITER_REMOVE_OK
