# `mcj aot` Android & OpenJDK Differential Conformance Suites

Differential conformance test harness verifying `mcj aot` against reference OpenJDK `java` across real **Android ART run-tests**, **OpenJDK HotSpot / `java.lang` / `java.util` / `javac` jtreg tests**, and **real-world arbitrary JARs**.

## Suites & Tiers

| Tier | Suite (`--suite`) | Source | Count | Coverage |
|---|---|---|---|---|
| **1A** | `art-core` | AOSP `platform/art/test/` | 57 | OOP, interfaces, miranda methods, enums, `<clinit>`, exceptions, NPE, `instanceof`, `checkcast`, arrays, `System.arraycopy`, monitors/threads, strings, reflection, NIO buffer |
| **1B** | `art-opcodes` | AOSP `platform/art/test/` | 28 | `003-omnibus-opcodes` (13 pure-spec sub-suites), int/long/float/double math, overflow, div-by-0, unsigned math, shifts, bitwise, conversions, `tableswitch`/`lookupswitch`, bounds |
| **2A** | `openjdk-hotspot` | OpenJDK `test/hotspot/jtreg/` + `test/langtools/tools/javac/` | 54 | Floating-point (`frem`/`drem`/NaN/FMA), integer overflow, arraycopy, exception handlers, monitors, `invokedynamic` (`StringConcatFactory`, `LambdaMetafactory`, method refs, `SwitchBootstraps`, records/patterns) |
| **2B** | `openjdk-lang` | OpenJDK `test/jdk/java/lang/` + `java/math/` | 64 | `Boolean`, `Byte`, `Short`, `Integer`, `Long`, `Float`, `Double`, `Character`, `Math`, `StrictMath`, `Enum`, `String`, `StringBuilder`, `BigInteger`, `BigDecimal` |
| **2C** | `openjdk-util` | OpenJDK `test/jdk/java/util/` + `java/io/` + `java/nio/Buffer/` | 58 | `ArrayList`, `HashMap`, `LinkedHashMap`, `TreeMap`, `PriorityQueue`, `Arrays`, `Collections`, `BitSet`, `Base64`, `Objects`, `regex`, `ByteArray{Input,Output}Stream`, `Data{Input,Output}Stream`, `ByteBuffer`/`CharBuffer` |
| **3** | `real-jars` | Self-contained drivers + local Maven/Gradle JARs | 15 | Modern Java 17–27 `invokedynamic` JARs, `MANIFEST.MF` `Main-Class` auto-detection + embedded resources, multi-JAR `-cp`, Kotlin JAR, plus real open-source JARs (`commons-codec`, `commons-lang3`, `re2j`, `asm`, `gson`, `snakeyaml`, `junit4+hamcrest`, `okio+kotlin-stdlib`) |

ART tests requiring JNI (`.cc`), `smali`, `jasmin`, `dalvik.system.*`, or ART-specific exception detail-message wording are tracked separately in [manifests/art-excluded.json](manifests/art-excluded.json).

## Quick Start

1. **Fetch upstream ART & OpenJDK test sources** (cached in `~/.cache/mcj/spec-tests/`, shallow blobless sparse checkout — never committed to git):
   ```bash
   python3 tests/aot_spec/setup_suites.py
   ```

2. **Run targeted or full suites**:
   ```bash
   # Fast Tier 1 Android ART suites
   python3 tests/aot_spec/run_spec_tests.py --suite art-core --suite art-opcodes --jobs 16

   # OpenJDK suites
   python3 tests/aot_spec/run_spec_tests.py --suite openjdk-hotspot --suite openjdk-lang --suite openjdk-util --jobs 16

   # Tier 3 real-world JARs
   python3 tests/aot_spec/run_spec_tests.py --suite real-jars --jobs 8

   # Everything + JSON report
   python3 tests/aot_spec/run_spec_tests.py --all --jobs 16 --json /tmp/mcj-aot-spec.json

   # Filter by substring or #tag
   python3 tests/aot_spec/run_spec_tests.py --all --filter 012-math -v
   python3 tests/aot_spec/run_spec_tests.py --all --filter '#indy' -v

   # Forward GC mode or arbitrary mcj aot flags
   python3 tests/aot_spec/run_spec_tests.py --all --gc=stw --jobs 16
   python3 tests/aot_spec/run_spec_tests.py --all --gc=none --aot-flag=--no-obj-cache --jobs 16
   ```

3. **Run AOT compile-speed & GC/allocator benchmarks** (`CoreTest`, `gson`, `okio-kotlin`, `commons-lang3`, `junit4`, `apksigner`, `d8`):
   ```bash
   python3 tests/aot_spec/bench_aot.py --json /tmp/mcj-aot-bench.json
   python3 tests/aot_spec/bench_aot.py --only CoreTest,gson,okio-kotlin,apksigner,d8 --opts 1,3 --jobs-list 1,16 --baseline-json /tmp/mcj-aot-bench-572f80c.json
   python3 tests/aot_spec/bench_aot.py --skip-compile --rt-opt 3
   ```

## How Each Test Runs

1. Packages sources (and resources, if any) into a `.jar` with `META-INF/MANIFEST.MF` (`Main-Class` and optional `Class-Path`).
2. Runs on reference OpenJDK `java` -> captures exact stdout & exit code (cached under `~/.cache/mcj/spec-tests/built_jars/` keyed by source content hash + `javac` version; pass `--no-jar-cache` to bypass).
3. Compiles the JAR(s) with `mcj aot` into a native binary and executes it.
4. Diffs stdout & exit code byte-for-byte and buckets every result:
   - `PASS`: exact stdout and exit-code match.
   - `AOT_COMPILE_FAIL`: `mcj aot` failed/crashed before C++ compilation.
   - `CXX_COMPILE_FAIL`: generated C++ failed to compile or link via `g++`.
   - `RUNTIME_CRASH`: native binary crashed (signal / uncaught C++ or Java exception when reference exited 0).
   - `OUTPUT_MISMATCH`: native binary ran to completion with differing stdout or exit code.
   - `TIMEOUT`: exceeded compile or execution timeout.
   - `SKIP`: optional local Maven/Gradle JAR dependency not found on this machine.
