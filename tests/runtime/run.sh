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
run_case TreeMapCompactTest TREE_MAP_COMPACT_OK
run_case ConcurrentJoinTest CONCURRENT_JOIN_OK
run_case CollectionSuperclassTest COLLECTION_SUPERCLASS_OK
run_case ArraysRangeTest ARRAYS_RANGE_OK
run_case CopyOnWriteArraySetTest COW_SET_OK
run_case ReadWriteLockTest RWLOCK_OK
run_case ListDispatchTest LIST_DISPATCH_OK
run_case ZipFileConcurrentTest ZIPFILE_CONCURRENT_OK
run_case MonitorContentionTest MONITOR_CONTENTION_OK
run_case ByteArrayStreamSubTest BYTE_ARRAY_STREAM_SUB_OK
run_case ObjectOutputStreamTest OBJECT_OUTPUT_STREAM_OK
run_case GcLargeAndLazySlabTest GC_LARGE_LAZY_SLAB_OK
run_case TurbineStdlibTest TURBINE_STDLIB_OK
run_case MapFastPathTest MAP_FAST_PATH_OK
run_case ListGcDtorTest LIST_GC_DTOR_OK
run_case ListVecGcTest LIST_VEC_GC_OK
run_case Fr48ClassLoaderTest FR48_CLASSLOADER_OK
run_case Fr48RegexTest FR48_REGEX_OK
run_case Fr49ArenaTrimTest FR49_ARENA_TRIM_OK
run_case Fr49EpRuntimeTest FR49_EP_RUNTIME_OK
run_case Fr49MapSubclassTest FR49_MAP_SUBCLASS_OK
run_case Fr50DoubleStreamTest FR50_DOUBLE_STREAM_OK
run_case Fr8ExecutorTest FR8_EXECUTOR_OK
run_case Fr8MapSetOptTest FR8_MAP_SET_OPT_OK
run_case Fr53AdaptiveArenaTest FR53_ADAPTIVE_ARENA_OK
run_case Fr58ThreadPoolTest FR58_THREAD_POOL_OK

# Fr48Jdk15StreamTest uses JDK 15–16 APIs (String.translateEscapes, Stream.toList);
# TurbineStdlibJdk21Test, LinkedHashMapFlatTest, ColFastPathTest, and JdkStubsTest
# use JDK 19–21 APIs (SequencedSet, StringBuilder.repeat, Duration.isPositive,
# MatchException, HashMap.newHashMap/HashSet.newHashSet).
java_major=""
if [[ -n "$java_bin" ]]; then
  java_major=$("$java_bin" -version 2>&1 | sed -n 's/.*version "\([0-9][0-9]*\).*/\1/p' | head -n1 || true)
fi
if [[ -z "$java_major" || "$java_major" -ge 16 ]]; then
  run_case Fr48Jdk15StreamTest FR48_JDK15_STREAM_OK
else
  echo "Fr48Jdk15StreamTest: SKIP (requires JDK 16+; active java major=${java_major})"
fi
if [[ -n "$java_major" && "$java_major" -ge 21 ]]; then
  jdk21_home="${JAVA_HOME:-$(cd "$(dirname "$(readlink -f "$java_bin")")/.." && pwd)}"
  if [[ -z "${JAVA_HOME:-}" && -f "$jdk21_home/jmods/java.base.jmod" ]]; then
    JAVA_HOME="$jdk21_home" run_case TurbineStdlibJdk21Test TURBINE_JDK21_OK
    JAVA_HOME="$jdk21_home" run_case LinkedHashMapFlatTest LINKED_HASH_MAP_FLAT_OK
    JAVA_HOME="$jdk21_home" run_case ColFastPathTest COL_FAST_PATH_OK
  else
    run_case TurbineStdlibJdk21Test TURBINE_JDK21_OK
    run_case LinkedHashMapFlatTest LINKED_HASH_MAP_FLAT_OK
    run_case ColFastPathTest COL_FAST_PATH_OK
  fi

  # JdkStubsTest exercises --jdk-home jmods (SimpleFileVisitor), ResourceBundle
  # (ListResourceBundle + embedded .properties), Module, TimeZone, InetAddress,
  # ZIP FileSystem, and Files.walkFileTree.
  js_javac="${jdk21_home}/bin/javac"
  [[ -x "$js_javac" ]] || js_javac=$(command -v javac || true)
  js_jar_bin="${jdk21_home}/bin/jar"
  [[ -x "$js_jar_bin" ]] || js_jar_bin=$(command -v jar || true)
  if [[ -f "$jdk21_home/jmods/java.base.jmod" && -n "$js_javac" && -n "$js_jar_bin" ]]; then
    js_cls="$t/jdkstubs_classes"
    js_jar="$t/jdkstubs.jar"
    mkdir -p "$js_cls"
    "$js_javac" -d "$js_cls" "$root/tests/runtime/JdkStubsTest.java"
    printf 'msg=embedded-ok\n' > "$js_cls/jdkstubs_test.properties"
    "$js_jar_bin" cf "$js_jar" -C "$js_cls" .
    ref=$("$java_bin" -cp "$js_jar" JdkStubsTest)
    [[ "$ref" == "JDK_STUBS_OK" ]] || { echo "FAIL (JdkStubsTest JVM ref): $ref"; exit 1; }
    echo "JdkStubsTest JVM ref: $ref"
    for gc in stw none; do
      js_bin="$t/JdkStubsTest_${gc}"
      "$mcj" aot --no-android --jdk-home "$jdk21_home" --main JdkStubsTest \
        --keep 'JdkStubsTest$SampleBundle*' --gc="$gc" -O1 "$js_jar" -o "$js_bin"
      out=$("$js_bin")
      [[ "$out" == "JDK_STUBS_OK" ]] || { echo "FAIL (JdkStubsTest --gc=$gc): $out"; exit 1; }
      echo "JdkStubsTest AOT --gc=$gc: $out"
    done

    # Fr53DurationLocaleTest exercises Duration.of/plus/minus(long, TemporalUnit)
    # and --jdk-home CLDR/LocaleProviderAdapter formatting + ResourceBundle chains.
    f53_cls="$t/fr53_classes"
    f53_jar="$t/fr53.jar"
    mkdir -p "$f53_cls"
    "$js_javac" -d "$f53_cls" "$root/tests/runtime/Fr53DurationLocaleTest.java"
    "$js_jar_bin" cf "$f53_jar" -C "$f53_cls" .
    ref=$("$java_bin" -cp "$f53_jar" Fr53DurationLocaleTest)
    [[ "$ref" == "FR53_DURATION_LOCALE_OK" ]] || { echo "FAIL (Fr53DurationLocaleTest JVM ref): $ref"; exit 1; }
    echo "Fr53DurationLocaleTest JVM ref: $ref"
    for gc in stw none; do
      f53_bin="$t/Fr53DurationLocaleTest_${gc}"
      "$mcj" aot --no-android --jdk-home "$jdk21_home" --main Fr53DurationLocaleTest \
        --gc="$gc" -O1 "$f53_jar" -o "$f53_bin"
      out=$("$f53_bin")
      [[ "$out" == "FR53_DURATION_LOCALE_OK" ]] || { echo "FAIL (Fr53DurationLocaleTest --gc=$gc): $out"; exit 1; }
      echo "Fr53DurationLocaleTest AOT --gc=$gc: $out"
    done
  else
    echo "JdkStubsTest: SKIP (requires JDK 21+ with jmods/java.base.jmod, javac, and jar)"
    echo "Fr53DurationLocaleTest: SKIP (requires JDK 21+ with jmods/java.base.jmod, javac, and jar)"
  fi
else
  echo "TurbineStdlibJdk21Test: SKIP (requires JDK 21+; active java major=${java_major:-none})"
  echo "LinkedHashMapFlatTest: SKIP (requires JDK 21+; active java major=${java_major:-none})"
  echo "ColFastPathTest: SKIP (requires JDK 21+; active java major=${java_major:-none})"
  echo "JdkStubsTest: SKIP (requires JDK 21+; active java major=${java_major:-none})"
  echo "Fr53DurationLocaleTest: SKIP (requires JDK 21+; active java major=${java_major:-none})"
fi

# ReferenceTest: MCJ_BK_REF subclass layout, ReferenceQueue, and pressure-gated SoftReference.
ref_src="$root/tests/runtime/ReferenceTest.java"
if [[ -n "$java_bin" ]]; then
  ref_out=$("$java_bin" "$ref_src" --mode=jvm)
  [[ "$ref_out" == "REFERENCE_OK" ]] || { echo "FAIL (ReferenceTest JVM ref): $ref_out"; exit 1; }
  echo "ReferenceTest JVM ref: $ref_out"
fi
for gc in stw none; do
  ref_bin="$t/ReferenceTest_${gc}"
  "$mcj" aot --no-android --gc="$gc" -O1 "$ref_src" -o "$ref_bin"
  if [[ "$gc" == "stw" ]]; then
    ref_out=$(MCJ_GC_THRESHOLD_MB=8 "$ref_bin" --mode=stw)
  else
    ref_out=$("$ref_bin" --mode=none)
  fi
  [[ "$ref_out" == "REFERENCE_OK" ]] || { echo "FAIL (ReferenceTest --gc=$gc): $ref_out"; exit 1; }
  echo "ReferenceTest AOT --gc=$gc: $ref_out"
done

# Compile FunctionalHooksTest with javac so real invokedynamic LambdaMetafactory
# IndyLambda classes (and inherited default-method hooks like Guava Predicate) are exercised.
javac_bin="${JAVA_HOME:+$JAVA_HOME/bin/javac}"
if [[ -z "$javac_bin" || ! -x "$javac_bin" ]]; then
  javac_bin=$(command -v javac || true)
fi
if [[ -n "$javac_bin" ]]; then
  jar_bin="$(dirname "$javac_bin")/jar"
  [[ -x "$jar_bin" ]] || jar_bin=$(command -v jar)
  fh_src="$root/tests/runtime/FunctionalHooksTest.java"
  fh_cls="$t/fh_classes"
  fh_jar="$t/fh.jar"
  mkdir -p "$fh_cls"
  "$javac_bin" -d "$fh_cls" "$fh_src"
  if [[ -n "$java_bin" ]]; then
    ref=$("$java_bin" -cp "$fh_cls" FunctionalHooksTest)
    [[ "$ref" == "FUNCTIONAL_HOOKS_OK" ]] || { echo "FAIL (FunctionalHooksTest JVM ref): $ref"; exit 1; }
    echo "FunctionalHooksTest JVM ref: $ref"
  fi
  (cd "$fh_cls" && "$jar_bin" cf "$fh_jar" .)
  for gc in stw none; do
    bin="$t/FunctionalHooksTest_jar_${gc}"
    "$mcj" aot --no-android --main FunctionalHooksTest --gc="$gc" -O1 "$fh_jar" -o "$bin"
    out=$("$bin")
    [[ "$out" == "FUNCTIONAL_HOOKS_OK" ]] || { echo "FAIL (FunctionalHooksTest jar --gc=$gc): $out"; exit 1; }
    echo "FunctionalHooksTest (javac jar) AOT --gc=$gc: $out"
  done

  # Compile StringInlineGcTest with javac so StringConcatFactory (mcj_str_concat)
  # and AbstractStringBuilder.substring(II) are exercised, and run STW under an
  # 8M arena to stress GC slab refills & unpinned-source snapshots.
  si_src="$root/tests/runtime/StringInlineGcTest.java"
  si_cls="$t/si_classes"
  si_jar="$t/si.jar"
  mkdir -p "$si_cls"
  "$javac_bin" -d "$si_cls" "$si_src"
  if [[ -n "$java_bin" ]]; then
    ref=$("$java_bin" -cp "$si_cls" StringInlineGcTest)
    [[ "$ref" == "STRING_INLINE_GC_OK" ]] || { echo "FAIL (StringInlineGcTest JVM ref): $ref"; exit 1; }
    echo "StringInlineGcTest JVM ref: $ref"
  fi
  (cd "$si_cls" && "$jar_bin" cf "$si_jar" .)
  for gc in stw none; do
    bin="$t/StringInlineGcTest_jar_${gc}"
    "$mcj" aot --no-android --main StringInlineGcTest --gc="$gc" -O1 "$si_jar" -o "$bin"
    if [[ "$gc" == "stw" ]]; then
      out=$("$bin" --mcj-gc-arena=8M)
    else
      out=$("$bin")
    fi
    [[ "$out" == "STRING_INLINE_GC_OK" ]] || { echo "FAIL (StringInlineGcTest jar --gc=$gc): $out"; exit 1; }
    echo "StringInlineGcTest (javac jar) AOT --gc=$gc: $out"
  done

  # LazyFrameTraceTest (JDK 17+ compatible): exercises opt-in --aot-opt=+lazy-frame
  # cold-path McjStackFrame push/pop, unwind parity, and inline array/div/checkcast.
  lf_src="$root/tests/runtime/LazyFrameTraceTest.java"
  lf_cls="$t/lf_classes"
  lf_jar="$t/lf.jar"
  mkdir -p "$lf_cls"
  "$javac_bin" -d "$lf_cls" "$lf_src"
  if [[ -n "$java_bin" ]]; then
    ref=$("$java_bin" -cp "$lf_cls" LazyFrameTraceTest)
    [[ "$ref" == "LAZY_FRAME_TRACE_OK" ]] || { echo "FAIL (LazyFrameTraceTest JVM ref): $ref"; exit 1; }
    echo "LazyFrameTraceTest JVM ref: $ref"
  fi
  (cd "$lf_cls" && "$jar_bin" cf "$lf_jar" .)
  for gc in stw none; do
    bin="$t/LazyFrameTraceTest_jar_${gc}"
    "$mcj" aot --no-android --main LazyFrameTraceTest --aot-opt=+lazy-frame --gc="$gc" -O1 "$lf_jar" -o "$bin"
    out=$("$bin")
    [[ "$out" == "LAZY_FRAME_TRACE_OK" ]] || { echo "FAIL (LazyFrameTraceTest jar --gc=$gc): $out"; exit 1; }
    echo "LazyFrameTraceTest (javac jar) AOT --gc=$gc: $out"
  done

  # InlineFastOpsTest (JDK 17+ compatible): exercises opt-in --aot-opt=+inline-fast-ops
  # inline array/div/checkcast/instanceof fast paths and IndyLambda SAM adapter casts.
  ifo_src="$root/tests/runtime/InlineFastOpsTest.java"
  ifo_cls="$t/ifo_classes"
  ifo_jar="$t/ifo.jar"
  mkdir -p "$ifo_cls"
  "$javac_bin" -d "$ifo_cls" "$ifo_src"
  if [[ -n "$java_bin" ]]; then
    ref=$("$java_bin" -cp "$ifo_cls" InlineFastOpsTest)
    [[ "$ref" == "INLINE_FAST_OPS_OK" ]] || { echo "FAIL (InlineFastOpsTest JVM ref): $ref"; exit 1; }
    echo "InlineFastOpsTest JVM ref: $ref"
  fi
  (cd "$ifo_cls" && "$jar_bin" cf "$ifo_jar" .)
  for gc in stw none; do
    bin="$t/InlineFastOpsTest_jar_${gc}"
    "$mcj" aot --no-android --main InlineFastOpsTest --aot-opt=+inline-fast-ops --gc="$gc" -O1 "$ifo_jar" -o "$bin"
    out=$("$bin")
    [[ "$out" == "INLINE_FAST_OPS_OK" ]] || { echo "FAIL (InlineFastOpsTest jar --gc=$gc): $out"; exit 1; }
    echo "InlineFastOpsTest (javac jar) AOT --gc=$gc: $out"
  done

  # AotDevirtTest (JDK 17+ compatible): exercises widened closed-world devirt,
  # IndyLambda method-ref devirt, leaf klass==ci, cached string literals, and
  # lazy-frame inline clinit stack traces (requires javac -g for line check).
  dev_src="$root/tests/runtime/AotDevirtTest.java"
  dev_cls="$t/dev_classes"
  dev_jar="$t/dev.jar"
  mkdir -p "$dev_cls"
  "$javac_bin" -g -d "$dev_cls" "$dev_src"
  if [[ -n "$java_bin" ]]; then
    ref=$("$java_bin" -cp "$dev_cls" AotDevirtTest)
    [[ "$ref" == "AOT_DEVIRT_OK" ]] || { echo "FAIL (AotDevirtTest JVM ref): $ref"; exit 1; }
    echo "AotDevirtTest JVM ref: $ref"
  fi
  (cd "$dev_cls" && "$jar_bin" cf "$dev_jar" .)
  for gc in stw none; do
    bin="$t/AotDevirtTest_jar_${gc}"
    "$mcj" aot --no-android --main AotDevirtTest --aot-opt=+lazy-frame,+inline-fast-ops --gc="$gc" -O1 "$dev_jar" -o "$bin"
    out=$("$bin")
    [[ "$out" == "AOT_DEVIRT_OK" ]] || { echo "FAIL (AotDevirtTest jar --gc=$gc): $out"; exit 1; }
    echo "AotDevirtTest (javac jar) AOT --gc=$gc: $out"
  done

  # UnwindFrameTest (JDK 17+ with jmods/java.base.jmod for AtomicIntegerFieldUpdater):
  # exercises opt-in --aot-opt=+unwind-frames native unwind stack traces, StackWalker,
  # synchronized/try-catch unwind, and SCC stack-limit SOE guards.
  uw_jdk="${JAVA_HOME:-$(cd "$(dirname "$(readlink -f "$javac_bin")")/.." && pwd)}"
  if [[ -f "$uw_jdk/jmods/java.base.jmod" ]]; then
    uw_src="$root/tests/runtime/UnwindFrameTest.java"
    uw_cls="$t/uw_classes"
    uw_jar="$t/uw.jar"
    mkdir -p "$uw_cls"
    "$javac_bin" -d "$uw_cls" "$uw_src"
    if [[ -n "$java_bin" ]]; then
      ref=$("$java_bin" -cp "$uw_cls" UnwindFrameTest)
      [[ "$ref" == "UNWIND_FRAME_OK" ]] || { echo "FAIL (UnwindFrameTest JVM ref): $ref"; exit 1; }
      echo "UnwindFrameTest JVM ref: $ref"
    fi
    (cd "$uw_cls" && "$jar_bin" cf "$uw_jar" .)
    for gc in stw none; do
      bin="$t/UnwindFrameTest_jar_${gc}"
      "$mcj" aot --no-android --jdk-home "$uw_jdk" --main UnwindFrameTest --aot-opt=+unwind-frames --gc="$gc" -O1 "$uw_jar" -o "$bin"
      out=$("$bin")
      [[ "$out" == "UNWIND_FRAME_OK" ]] || { echo "FAIL (UnwindFrameTest jar --gc=$gc): $out"; exit 1; }
      echo "UnwindFrameTest (javac jar) AOT --gc=$gc: $out"
    done
  else
    echo "UnwindFrameTest: SKIP (requires JDK 17+ with jmods/java.base.jmod)"
  fi

  # AotHotLoopTest (JDK 17+ compatible, no --jdk-home required): exercises two-pass
  # vdisp-hub unwind-frames guards, per-edge notail, clinit_covered_by, 16-slot
  # mixed vdisp cache, and $assertionsDisabled branch weights.
  ahl_src="$root/tests/runtime/AotHotLoopTest.java"
  ahl_cls="$t/ahl_classes"
  ahl_jar="$t/ahl.jar"
  mkdir -p "$ahl_cls"
  "$javac_bin" -d "$ahl_cls" "$ahl_src"
  if [[ -n "$java_bin" ]]; then
    ref=$("$java_bin" -cp "$ahl_cls" AotHotLoopTest)
    [[ "$ref" == "AOT_HOT_LOOP_OK" ]] || { echo "FAIL (AotHotLoopTest JVM ref): $ref"; exit 1; }
    echo "AotHotLoopTest JVM ref: $ref"
  fi
  (cd "$ahl_cls" && "$jar_bin" cf "$ahl_jar" .)
  for gc in stw none; do
    bin="$t/AotHotLoopTest_jar_${gc}"
    "$mcj" aot --no-android --main AotHotLoopTest --aot-opt=+unwind-frames --gc="$gc" -O1 "$ahl_jar" -o "$bin"
    out=$("$bin")
    [[ "$out" == "AOT_HOT_LOOP_OK" ]] || { echo "FAIL (AotHotLoopTest jar --gc=$gc): $out"; exit 1; }
    echo "AotHotLoopTest (javac jar) AOT --gc=$gc: $out"
  done

  # Fr8AotHotTest (JDK 17+ compatible, no --jdk-home required): exercises inline
  # discarded getClass/Objects.requireNonNull, exact checkcast unreachable,
  # preserve_most inline stack guard, and McjObj hashCode/equals TLS cache.
  fah_src="$root/tests/runtime/Fr8AotHotTest.java"
  fah_cls="$t/fah_classes"
  fah_jar="$t/fah.jar"
  mkdir -p "$fah_cls"
  "$javac_bin" -d "$fah_cls" "$fah_src"
  if [[ -n "$java_bin" ]]; then
    ref=$("$java_bin" -cp "$fah_cls" Fr8AotHotTest)
    [[ "$ref" == "FR8_AOT_HOT_OK" ]] || { echo "FAIL (Fr8AotHotTest JVM ref): $ref"; exit 1; }
    echo "Fr8AotHotTest JVM ref: $ref"
  fi
  (cd "$fah_cls" && "$jar_bin" cf "$fah_jar" .)
  for gc in stw none; do
    bin="$t/Fr8AotHotTest_jar_${gc}"
    "$mcj" aot --no-android --main Fr8AotHotTest --aot-opt=+inline-fast-ops,+unwind-frames --gc="$gc" -O1 "$fah_jar" -o "$bin"
    out=$("$bin")
    [[ "$out" == "FR8_AOT_HOT_OK" ]] || { echo "FAIL (Fr8AotHotTest jar --gc=$gc): $out"; exit 1; }
    echo "Fr8AotHotTest (javac jar) AOT --gc=$gc: $out"
  done

  # UnsafeVarHandleTest exercises JDK 22+ byteArrayViewVarHandle CAS UOE semantics
  # and --jdk-home jmods (Atomic*FieldUpdater, VarHandle, Unsafe, Reflection, java.time).
  if [[ -n "$java_major" && "$java_major" -ge 22 ]]; then
    uvh_jdk="${JAVA_HOME:-$(cd "$(dirname "$(readlink -f "$javac_bin")")/.." && pwd)}"
    if [[ -f "$uvh_jdk/jmods/java.base.jmod" ]]; then
      uvh_src="$root/tests/runtime/UnsafeVarHandleTest.java"
      uvh_cls="$t/uvh_classes"
      uvh_jar="$t/uvh.jar"
      mkdir -p "$uvh_cls"
      "$javac_bin" -d "$uvh_cls" "$uvh_src"
      if [[ -n "$java_bin" ]]; then
        ref=$("$java_bin" \
          --add-exports java.base/jdk.internal.misc=ALL-UNNAMED \
          --add-exports java.base/jdk.internal.reflect=ALL-UNNAMED \
          --add-opens java.base/java.lang=ALL-UNNAMED \
          -cp "$uvh_cls" UnsafeVarHandleTest)
        [[ "$ref" == "UNSAFE_VARHANDLE_OK" ]] || { echo "FAIL (UnsafeVarHandleTest JVM ref): $ref"; exit 1; }
        echo "UnsafeVarHandleTest JVM ref: $ref"
      fi
      (cd "$uvh_cls" && "$jar_bin" cf "$uvh_jar" .)
      for gc in stw none; do
        bin="$t/UnsafeVarHandleTest_jar_${gc}"
        "$mcj" aot --no-android --jdk-home "$uvh_jdk" --main UnsafeVarHandleTest --gc="$gc" -O1 "$uvh_jar" -o "$bin"
        if [[ "$gc" == "stw" ]]; then
          out=$("$bin" --mcj-gc-arena=4M)
        else
          out=$("$bin")
        fi
        [[ "$out" == "UNSAFE_VARHANDLE_OK" ]] || { echo "FAIL (UnsafeVarHandleTest jar --gc=$gc): $out"; exit 1; }
        echo "UnsafeVarHandleTest (javac jar) AOT --gc=$gc: $out"
      done

      fvh_src="$root/tests/runtime/Fr49VarHandleTest.java"
      fvh_cls="$t/fvh_classes"
      fvh_jar="$t/fvh.jar"
      mkdir -p "$fvh_cls"
      "$javac_bin" -d "$fvh_cls" "$fvh_src"
      if [[ -n "$java_bin" ]]; then
        ref=$("$java_bin" -cp "$fvh_cls" Fr49VarHandleTest)
        [[ "$ref" == "FR49_VARHANDLE_OK" ]] || { echo "FAIL (Fr49VarHandleTest JVM ref): $ref"; exit 1; }
        echo "Fr49VarHandleTest JVM ref: $ref"
      fi
      (cd "$fvh_cls" && "$jar_bin" cf "$fvh_jar" .)
      for gc in stw none; do
        bin="$t/Fr49VarHandleTest_jar_${gc}"
        "$mcj" aot --no-android --jdk-home "$uvh_jdk" --main Fr49VarHandleTest --gc="$gc" -O1 "$fvh_jar" -o "$bin"
        out=$("$bin")
        [[ "$out" == "FR49_VARHANDLE_OK" ]] || { echo "FAIL (Fr49VarHandleTest jar --gc=$gc): $out"; exit 1; }
        echo "Fr49VarHandleTest (javac jar) AOT --gc=$gc: $out"
      done
    else
      echo "UnsafeVarHandleTest: SKIP (requires JDK 22+ with jmods/java.base.jmod)"
      echo "Fr49VarHandleTest: SKIP (requires JDK 22+ with jmods/java.base.jmod)"
    fi
  else
    echo "UnsafeVarHandleTest: SKIP (requires JDK 22+ with jmods/java.base.jmod; active java major=${java_major:-none})"
    echo "Fr49VarHandleTest: SKIP (requires JDK 22+ with jmods/java.base.jmod; active java major=${java_major:-none})"
  fi
else
  echo "FunctionalHooksTest: SKIP (javac not found; requires javac for invokedynamic LambdaMetafactory)"
  echo "StringInlineGcTest: SKIP (javac not found)"
  echo "LazyFrameTraceTest: SKIP (javac not found)"
  echo "InlineFastOpsTest: SKIP (javac not found)"
  echo "AotDevirtTest: SKIP (javac not found)"
  echo "UnwindFrameTest: SKIP (javac not found)"
  echo "AotHotLoopTest: SKIP (javac not found)"
  echo "Fr8AotHotTest: SKIP (javac not found)"
  echo "UnsafeVarHandleTest: SKIP (javac not found)"
  echo "Fr49VarHandleTest: SKIP (javac not found)"
fi

# C++ STW GC regression test: GcLargeObj landing between two arenas.
# Select the newest sealed (non-plugin-host) STW runtime archive so running
# after tests/aot_plugins in the same MCJ_CACHE_DIR never links a plugin-host .a.
rt_stw=""
for cand in $(ls -t "$MCJ_CACHE_DIR"/aot-rt/libmcj_rt_llvm_host_O1_gcstw_*.a 2>/dev/null || true); do
  if ! nm -g "$cand" 2>/dev/null | grep -q 'mcj_plugin_defining_loader'; then
    rt_stw="$cand"
    break
  fi
done
[[ -n "$rt_stw" ]] || { echo "FAIL: cached sealed STW libmcj_rt archive not found under $MCJ_CACHE_DIR/aot-rt"; exit 1; }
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
