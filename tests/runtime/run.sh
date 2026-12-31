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
run_case ConcurrentJoinTest CONCURRENT_JOIN_OK
run_case CollectionSuperclassTest COLLECTION_SUPERCLASS_OK
run_case ArraysRangeTest ARRAYS_RANGE_OK
run_case CopyOnWriteArraySetTest COW_SET_OK
run_case ReadWriteLockTest RWLOCK_OK

# C++ STW GC regression test: GcLargeObj landing between two arenas.
rt_stw=$(ls -t "$MCJ_CACHE_DIR"/aot-rt/libmcj_rt_llvm_host_O1_gcstw_*.a 2>/dev/null | head -n1 || true)
[[ -n "$rt_stw" ]] || { echo "FAIL: cached STW libmcj_rt archive not found under $MCJ_CACHE_DIR/aot-rt"; exit 1; }
cxx_bin=${CXX:-$(command -v clang++-19 || command -v clang++ || command -v g++)}
cxx_extra=()
if [[ "$(basename "$cxx_bin")" == clang* ]] && command -v g++ >/dev/null 2>&1; then
  gcc_dir=$(dirname "$(g++ -print-file-name=libstdc++.so)")
  [[ -d "$gcc_dir" ]] && cxx_extra+=("--gcc-install-dir=$gcc_dir")
fi
"$cxx_bin" "${cxx_extra[@]}" -std=c++20 -O2 -Wall -Wextra -Werror -DMCJ_GC_MODE=1 \
  -I"$root/src/native/runtime" \
  "$root/tests/runtime/test_large_between_arenas.cpp" "$rt_stw" \
  -lpthread -lz -lm -ldl -o "$t/test_large_between_arenas"
lba_out=$("$t/test_large_between_arenas")
echo "$lba_out" | grep -qx "LARGE_BETWEEN_ARENAS_OK" || { echo "FAIL (test_large_between_arenas): $lba_out"; exit 1; }
echo "test_large_between_arenas (STW): LARGE_BETWEEN_ARENAS_OK"
