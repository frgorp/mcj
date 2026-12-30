# mcj (my crappy javac)

An ultra-fast native C++20 Android-targeted Java & Kotlin compiler that emits JVM `.class` files, Android `.dex` (`classes.dex`), and **ahead-of-time (AOT) native machine code** (Linux `x86_64` & Android `arm64` ELF / `.so`) — bypassing Gradle, `javac`, and `d8`.

> **Design Philosophy — Direct Third-Party Compilation & Speed Over Deduplication**
>
> `mcj` intentionally grabs official third-party Java JARs and native C/C++ libraries (cached locally under `~/.cache/mcj/`, never committed as blobs) and compiles them **directly into self-contained native binaries**. **Code duplication across binaries is explicitly preferred over shared-library indirection or deduplication** whenever it improves execution speed, startup latency, or zero-dependency simplicity. For Android builds, `mcj`'s north star is dogfooding `mcj aot` to compile the Android SDK's own Java tools (`apksigner.jar`, `d8.jar` `D8`/`R8`) into cached native executables. Where Android ART and modern OpenJDK (17–25) diverge, `mcj aot` follows **OpenJDK semantics**.

## Quick Start

```bash
make build
make test
```

## Drop-In JDK Replacement (`mcj-jdk`)

Package `mcj` as a standard JDK overlay (`JAVA_HOME` drop-in) wrapping your installed JDK (`java`, `jlink`, `jar`, `keytool`, `jmods`, `release`) while replacing `bin/javac` with native `mcj`:

```bash
make jdk                                  # builds dist/mcj-jdk/
source dist/mcj-jdk/env.sh                # sets JAVA_HOME & PATH

# Or install to ~/.local/share/mcj-jdk + ~/.local/bin/mcj:
make install
source ~/.local/share/mcj-jdk/env.sh
```

Now any tool/script/Makefile calling `javac` uses native `mcj` transparently:
- `MCJ_STRICT=1` — disable automatic fallback to `javac.real` for unsupported JDK flags (e.g. annotation processors, `module-info.java`)
- `MCJ_VERBOSE=1` — print `mcj` timing stats and any fallback reason
- `MCJ_BYPASS=1` — temporarily pass straight through to `javac.real`
- **Gradle integration:** `./gradlew -I "$JAVA_HOME/gradle/mcj-init.gradle" <tasks>` forks Gradle `JavaCompile` tasks to `mcj-jdk/bin/javac`
- **Fast `d8` drop-in:** `mcj-d8 --output out/ classes/`
- **Distributable tarball:** `make tarball` -> `dist/mcj-jdk-linux-x86_64.tar.gz`

## Usage

```bash
# Build a standalone Gradle-free Android project (mcj.toml -> Maven/AARs -> aapt2 -> R.jar -> BuildConfig -> DEX -> signed APK)
./build/mcj build /path/to/memories --no-dex                                  # fast incremental edit-check
./build/mcj build /path/to/memories                                           # fast incremental + classes.dex
./build/mcj build /path/to/memories --apk /path/to/memories.apk               # standalone fresh debug APK (46.5 MB)
./build/mcj build /path/to/memories --release --apk /path/to/memories-rel.apk # R8-minified release APK (27.5 MB)
./build/mcj build /path/to/memories --bump-version --apk ./memories.apk       # monotonic versionCode stamp

# Run JUnit 4, Robolectric 4.x, Jetpack Compose UI & Roborazzi tests (zero Gradle!)
./build/mcj test /path/to/memories                                            # full suite (245/245 in 17.6s!)
./build/mcj test /path/to/memories --filter ModelContractTest                 # filtered test run (340 ms)
./build/mcj test /path/to/memories --filter ReadmeScreenshotTest -Dmemories.recordScreenshots=true

# Fast native static Android lint checks
./build/mcj lint /path/to/memories

# Compile Java or plain Kotlin -> .class AND direct Android classes.dex natively in C++
./build/mcj --stats -d out --dex out/classes.dex MyActivity.java

# Standalone native multi-threaded .class/.jar -> .dex (fast d8 replacement)
./build/mcj dex out/ -o classes.dex

# Ahead-of-time (AOT) compile Java, Kotlin, .class, or .jar -> native machine code (like ART dex2oat!)
./build/mcj aot MyApp.java -o ./myapp                                          # standalone Linux x86_64 ELF (default --gc=stw)
./build/mcj aot app.jar -j --gc=none -o ./myapp                                # max-speed parallel build + lock-free TLAB block allocator
./build/mcj aot MyApp.kt -o ./myktapp                                          # standalone Kotlin -> native ELF
./build/mcj aot MyApp.java --target android-arm64 -o ./myapp_arm64             # Android ARM64 PIE executable (NDK r27d)
./build/mcj aot MyApp.java --target android-arm64 --shared -o ./libmyapp.so    # Android ARM64 .so
./build/mcj aot app.jar --max-loc-per-tu=3000 --no-obj-cache --stats -o ./app  # tune TU sharding / bypass .o cache
./build/mcj --no-android --native ./myapp MyApp.java                           # single-command native build
```

## Conformance & Benchmarks

### Conformance Suites

| Suite | Result | Details |
|---|---:|---|
| **`mcj aot` Spec Suite** (`tests/aot_spec/run_spec_tests.py`) | **260 / 276 (94.2%)** | `art-core` 56/57 (98.2%), `art-opcodes` 27/28 (96.4%), `openjdk-hotspot` 51/54 (94.4%), `openjdk-lang` 62/64 (96.9%), `openjdk-util` 49/58 (84.5%), **`real-jars` 15/15 (100.0%)** (`gson`, `okio-kotlin`, `asm`, `commons-codec`, `commons-lang3`, `re2j`, `snakeyaml`, `junit4`, Kotlin JAR, modern Java 17–25 `invokedynamic`/records/switches). **0 compile failures, 0 timeouts, 0 SIGSEGVs.** |
| **`mcj-javac` Differential Suite** (`tests/javac/run_javac_tests.py`) | **254 / 261 (97.3%)** | `art-core` 57/57, `art-opcodes` 28/28, `openjdk-lang` 64/64, `openjdk-util` 58/58, `openjdk-hotspot` 47/54 + 14/14 positive & 8/8 negative diagnostic fixtures. |
| **AOT Runtime Unit Suite** (`src/native/runtime/runtime_test.cpp`) | **384 / 384 (`stw`) & 394 / 394 (`none`)** | 0 warnings on host GCC 15.2 (`-O2` + ASan/UBSan) and Android NDK ARM64 Clang (`MCJ_HAS_OPENSSL=0`). |

### Pure Android Java (11 files, 5,702 LOC -> 53 classes -> verified `classes.dex`)

| Toolchain | Compile `.class` | Emit `.dex` | Total |
|---|---:|---:|---:|
| `javac` (17) + `d8` | 1,297 ms | 1,496 ms | **2,793 ms** |
| **`mcj`** (warm `.mcjidx` cache) | 33.9 ms | 10.9 ms | **44.8 ms (62× faster)** |

### AOT Compile Speed (`mcj aot -O3 -j 16`, LOC-sharded TUs + cached PCH + `.o` cache + `gold`)

| Target | Classes (TUs) | Cold `.o` (warm rt+PCH) | Warm `.o` Cache |
|---|---:|---:|---:|
| `CoreTest` | 1 (1 TU) | ~315 ms | **64.6 ms** |
| `commons-lang3` | 17 (6 TUs) | ~685 ms | **94.5 ms** |
| `gson` | 69 (12 TUs) | ~750 ms | **108.7 ms** |
| `okio-kotlin` | 118 (26 TUs) | ~1,210 ms | **179.8 ms** |
| `junit4` | 183 (16 TUs) | ~1,196 ms | **195.1 ms** |

### AOT Runtime Execution & GC Modes (`-O3`, OpenJDK vs `--gc=stw` vs `--gc=none` TLAB block allocator)

| Workload | OpenJDK JVM | `mcj aot --gc=stw` | `mcj aot --gc=none` |
|---|---:|---:|---:|
| Cold startup (`CoreTest`, 20-run avg) | 33.32 ms | **2.18 ms (15.3× faster)** | **~2 ms** |
| Compute (`fib(40)` + 200M-iter loop) | 590 ms | **387 ms (1.52× faster)** | **387 ms** |
| `GcAllocBench` short (2M objects) | 58.7 ms (65.9 MB) | 594.1 ms (332.8 MB) | **99.4 ms (6.0× vs `stw`, 188.1 MB)** |
| `GcAllocBench` medium (500k objects) | 60.1 ms (82.9 MB) | 290.7 ms (193.9 MB) | **68.6 ms (4.2× vs `stw`, 157.9 MB)** |
| `GcAllocBench` stress (100k arrays) | 102.4 ms (308.5 MB) | 315.6 ms (409.5 MB) | **156.6 ms (2.0× vs `stw`, 402.2 MB)** |

### Android SDK Tool Dogfooding (`mcj aot` on Official SDK JARs)

| SDK Tool JAR | AOT Compile (`-j --gc=none`) | Native Execution vs. SDK JVM | Status |
|---|---:|---|---|
| **`apksigner.jar`** (`ApkSignerTool`, 265/628 cls, 57 TUs) | **1.56 s** (`-O1`, 5.7 MB ELF; `load=22ms, ir-gen=24ms`) | `verify --verbose` (46.5 MB APK): **0.17–0.19 s** (vs 0.37–1.31 s JVM, **2–7× faster**)<br>Default v2+v3+v4 `sign`: **0.52–0.53 s** (vs 1.03–3.55 s JVM, **2–6× faster**) | **100% Native** (PKCS#12 & JKS, v1/v2/v3/v4 sign, v2/v3/v4 verify; auto-dogfooded by `mcj build --apk` incl. `--no-java-fallback`) |
| **`d8.jar`** (`D8`, 5,506/6,591 cls, 36,373 mth, 253 TUs) | **36.8 s** (`-O0`, 177 MB ELF; `load=329ms, ir-gen=753ms, pch=13.3s, tu-cc=19.3s, link=2.46s`) | Compiles & links with 0 errors; enters `D8.main -> D8Command.parse` | **Compiles & links natively**; runtime execution falls back to JVM pending Phase B `java.nio.file.*` / stream stdlib |

### `memories` Android App (46k LOC Kotlin + Jetpack Compose + `kotlinx.serialization` -> 1,703 classes)

Verified on a live Android 16 (API 36 `x86_64`) emulator (`cmd package compile -m verify -f` + launch + UI screenshots):

| Metric | Gradle Debug | `mcj` Debug | `mcj` Release (R8) |
|---|---:|---:|---:|
| **APK Size** (`zipalign -c -P 16 4` + `apksigner verify` OK) | 48.04 MB (15 DEX) | **46.52 MB** (6 DEX, **-1.52 MB**) | **27.48 MB** (1 DEX) |
| **ART `dex2oat` Verification** (`hard / soft / app-lock`) | 0 / 0 / 0 | **0 / 0 / 0** | **0 / 0 / 0** |
| **Emulator Install Time** | 4,084 ms | **2,743–3,480 ms** | **2,801 ms** |
| **Emulator Cold Start (median)** | 2,495 ms | **2,302–2,376 ms** | **1,586–1,607 ms** (31.1 MB PSS) |
| No-op check (`UP-TO-DATE`) | ~3–5 s | **24.5 ms** | — |
| Hot APK repack + zipalign + **native `apksigner`** (`--no-java-fallback`) | ~15–30 s | **898 ms** | — |
| 1-file incremental edit -> signed APK (one-shot K2) | 2m 01s | **~6.8 s** | — |

## Known Compatibility Issues

### `mcj aot` (16 / 276 remaining spec gaps)
- **Conservative stack-scanning GC (`--gc=stw`)**: Dead stack/register references can keep a `WeakReference` alive across `System.gc()` (`art-core/072-reachability-fence`). Under `--gc=none`, memory is reclaimed only at process exit (`System.gc()` is a no-op).
- **StrictMath 1-ULP difference**: `StrictMath.atan2` delegates to host glibc `libm` rather than bit-exact `fdlibm` (`art-opcodes/123-inline-execute2`).
- **Closed-world / dynamic bytecode generation**: `ClassLoader.defineClass`, dynamic `java.lang.reflect.Proxy`, custom third-party JNI `.so` libraries (`ACC_NATIVE` outside modeled JDK APIs), and runtime `MethodHandles.Lookup.findVirtual` / direct `StringConcatFactory.makeConcat*` invocation (`openjdk-hotspot/indy/{FinalVirtualCallFromInterface,StringConcatBasic,StringConcatFactoryRepeatedConstants}`) are not supported (compile-time `invokedynamic` lambdas, string concat, record `ObjectMethods`, and Java 21 `SwitchBootstraps` work natively).
- **Unimplemented JDK APIs in the remaining 11 spec tests**: Java serialization (`ObjectOutputStream.writeObject`), `BigDecimal.add(BigDecimal, MathContext)`, `LongStream.boxed`, `RandomGenerator$JumpableGenerator.of`, and minor collection edge cases (`BitSet/StickySize`, `Collections/NCopies` Java 21 `List.reversed()`, `HashMap/NullKeyAtResize`, `PriorityQueue/{ForgetMeNot,NoNulls}`).
- **Android SDK Java tools (`apksigner.jar`, `d8.jar` `D8`/`R8`)**: `apksigner.jar` runs **natively** for `verify` (v2/v3/v4) and `sign` (v1/v2/v3/v4, PKCS#12 & JKS) via OpenSSL `libcrypto` (legacy v1-only native *verify* needs `Field.getGenericType()` `ParameterizedType` metadata; v1 *signing* works). `d8.jar` (`D8`/`R8`) compiles & links cleanly into a native binary (36.8 s), while runtime DEX/R8 execution currently falls back to the JVM (`--no-java-fallback` / `MCJ_NO_JAVA_FALLBACK=1` disables fallback) pending Phase B `java.nio.file.*` and stream runtime additions.

### `mcj-javac` (`src/java/`, 7 / 261 remaining spec gaps)
- **Java 21 JEP 440/441 record/guarded switch patterns** (`Guards`, `NestedDeconstructionPattern`, `NullSwitch`, `Switches` — 4/261).
- **DEX-ready lowering**: Lambdas and string concatenation emit synthetic `$$Lambda$N` classes and `StringBuilder` rather than `invokedynamic` (trading off 3 `indy`-reflection tests in `openjdk-hotspot`).
- **Classfile version**: Defaults to **v49.0** (auto-bumping to v52/v55 with `StackMapTable` for interface `default`/`static`/`private` methods); reflective `Class.isRecord()` / `Class.isSealed()` on HotSpot require v60/v61.
- **External `@Retention`**: Uses a curated lookup table for classpath annotations (same-file `@interface`s read `@Retention` directly).

See [AGENTS.md](AGENTS.md) for architecture details, [QUESTIONS.md](QUESTIONS.md) for open design questions, and [MIGRATE_FROM_GRADLE.md](MIGRATE_FROM_GRADLE.md) for migrating existing Gradle Android projects to `mcj.toml`.
