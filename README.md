# mcj (my could-be-better java)

> **AI-Authored & Experimental Disclaimer**
>
> This codebase and its documentation were substantially authored with AI assistance and are experimental. Review the implementation and verify outputs (tests, bytecode/DEX verification, APK signatures, and runtime behavior) before relying on `mcj` for critical or production builds.

An ultra-fast native C++20 Android-targeted Java & Kotlin compiler that emits JVM `.class` files, Android `.dex` (`classes.dex`), and **ahead-of-time (AOT) native machine code via direct opaque-pointer Clang/LLVM IR (`.ll`)** (Linux `x86_64` & Android `arm64` ELF / `.so`) — bypassing Gradle, `javac`, and `d8`.

> **Design Philosophy — Direct Third-Party Compilation & Speed Over Deduplication**
>
> `mcj` intentionally grabs official third-party Java JARs and native C/C++ libraries (cached locally under `~/.cache/mcj/`, never committed as blobs) and compiles them **directly into self-contained native binaries**. **Code duplication across binaries is explicitly preferred over shared-library indirection or deduplication** whenever it improves execution speed, startup latency, or zero-dependency simplicity. For Android builds, `mcj`'s north star is dogfooding `mcj aot` to compile the Android SDK's own Java tools (`apksigner.jar`, `d8.jar` `D8`/`R8`) into cached native executables. Where Android ART and modern OpenJDK (17–25) diverge, `mcj aot` follows **OpenJDK semantics**.

> **Scope & Design Assumptions for `mcj aot` (Short-Lived Tools, Sealed by Default)**
>
> - **Short-lived CLI / build-tool applications:** `mcj aot` is designed for **short-lived command-line and build-tool processes** (such as Android SDK tools like `apksigner`, `d8`, and `r8`), not long-running server daemons. To maximize startup speed, peak throughput, and runtime simplicity, it intentionally makes runtime concessions — most notably its memory management (**simple stop-the-world conservative mark-sweep `--gc=stw`** or a **no-GC bump-pointer TLAB block allocator `--gc=none`** that reclaims memory at process exit, rather than a concurrent/generational GC) and **no runtime JIT or speculative deoptimization tiering**.
> - **Sealed by default:** `mcj aot` compiles the application and its known plugins together. Ordinary sealed binaries have no runtime compiler dependency. Reflection proxies do not require runtime bytecode generation. To load previously unseen, trusted JARs on a Linux development machine, explicitly enable [AOT plugins](#aot-plugins).

## Quick Start

### Prerequisites
- C++20 compiler (`g++ >= 11` or `clang++ >= 14`), `cmake >= 3.16`, `zlib1g-dev`, `pthreads`
- **For `mcj aot`**: **Clang/LLVM >= 18** (`clang`/`clang++` on `PATH`, `/usr/lib/llvm-*/bin/clang`, or `MCJ_CLANG=/path/to/clang`) for Linux `host` binaries, and Android NDK (e.g. NDK r27d LTS Clang 18) for `--target android-arm64`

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
./build/mcj build /path/to/memories --apk /path/to/memories.apk               # standalone fresh debug APK (41.4 MB, native multi-DEX)
./build/mcj build /path/to/memories --release --apk /path/to/memories-rel.apk # R8-minified release APK (27.5 MB)
./build/mcj build /path/to/memories --bump-version --apk ./memories.apk       # monotonic versionCode stamp
./build/mcj build /path/to/memories --clean --clean-global-cache --apk ./memories.apk

# Run JUnit 4, Robolectric 4.x, Jetpack Compose UI & Roborazzi tests (zero Gradle!)
./build/mcj test /path/to/memories                                            # full suite (245/245 in 17.6s!)
./build/mcj test /path/to/memories --filter ModelContractTest                 # filtered test run (340 ms)
./build/mcj test /path/to/memories --filter ReadmeScreenshotTest -Dmemories.recordScreenshots=true

# Fast native static Android lint checks
./build/mcj lint /path/to/memories

# Compile Java natively in C++ (or Kotlin via K2) -> .class AND direct Android classes.dex
./build/mcj --stats -d out --dex out/classes.dex MyActivity.java

# Standalone native multi-threaded .class/.jar -> .dex (fast d8 replacement)
./build/mcj dex out/ -o classes.dex

# Fast zero-Gradle APK repacker (for Flutter / React Native / hybrid apps: raw ZIP passthrough, AXML version stamp, 16KB zipalign, native AOT apksigner)
./build/mcj repack base.apk -o app.apk --replace assets/index.android.bundle=bundle.hbc:stored --version-code 54 --version-name 1.0.54 --no-java-fallback

# Ahead-of-time (AOT) compile Java, Kotlin, .class, or .jar -> native machine code via pure Clang/LLVM IR
./build/mcj aot MyApp.java -o ./myapp                                          # standalone Linux x86_64 ELF (default -O3, --gc=stw)
./build/mcj aot app.jar -j --gc=none -o ./myapp                                # max-speed parallel build + lock-free TLAB block allocator
./build/mcj aot MyApp.java --emit-llvm -o ./myapp.ll                           # emit standalone opaque-pointer LLVM IR (.ll)
./build/mcj aot MyApp.kt -o ./myktapp                                          # standalone Kotlin -> native ELF
./build/mcj aot MyApp.java --target android-arm64 -o ./myapp_arm64             # Android ARM64 PIE executable (NDK r27d Clang)
./build/mcj aot MyApp.java --target android-arm64 --shared -o ./libmyapp.so    # Android ARM64 .so
./build/mcj aot app.jar --keep-ir --max-loc-per-tu=3000 --no-obj-cache --stats -o ./app
./build/mcj --no-android --native ./myapp MyApp.java                           # single-command native build
```

### AOT plugins

**If the JARs are known at build time**, pass them as explicit inputs, not just `-cp` entries:

```bash
./build/mcj aot --main app.Main host.jar plugin.jar dep.jar -o host
```

A sealed host using `URLClassLoader` or `ServiceLoader` can bind the original JAR contents to compiled classes and service descriptors. A relocated byte-identical JAR works; an unbaked or changed JAR raises `ClassNotFoundException`. No plugin DSO or compiler is needed at runtime. This uses OpenSSL for SHA-256 (install `libssl-dev` before building `mcj`). `--no-bake-plugins` disables baking. Sealed baking shares one class namespace: avoid duplicate classes and rebuild the executable when a plugin changes.

**If JARs are selected at runtime**, use an experimental Linux development host:

```bash
./build/mcj aot --open-world host.jar -o host       # alias: --allow-plugins
./build/mcj aot --open-pkg app.api host.jar -o host # restrict direct extension to this package tree
```

Unrestricted mode retains all input classes and methods. `--open-pkg` is repeatable; it retains matching APIs and allows the compiler to prune and specialize unrelated host code. This is an optimization contract, **not a sandbox**. Only use trusted JARs, toolchains and cache directories. Keep the `host.mcjhost` manifest, `mcj` binary, runtime sources, Clang and native `ld` available. Open mode is not available with ThinLTO or Android cross-compilation.

`URLClassLoader` compiles its local JAR URLs as one bundle on first lookup. Add URLs before loading; adding a new URL afterwards throws `UnsupportedOperationException`. A parent loader supplies its own classes and layout metadata to children. Each loader owns its class identities, and registered code, static roots and defining loaders remain resident until process exit. `ClassLoader.defineClass(String, byte[], int, int)` compiles a new layer per definition, so prefer a JAR bundle for many classes. Use `Class.forName(name, initialize, loader)` for explicit isolation. Single-argument `Class.forName` and some reflection type descriptors still use a global name registry, so colliding names can resolve to a sibling. Arbitrary custom loader policies, class unloading, module/access checks and checked-exception wrapping for proxies are not provided.

`MCJ_PLUGIN_CACHE` overrides the executable cache directory (default: `$MCJ_CACHE_DIR/plugin-cache` or `~/.cache/mcj/plugin-cache`). `MCJ_PLUGIN_OPT=0|1|2|3` selects the plugin optimization level (default `1`). Cache identity covers the host ABI, compiler/toolchain, GC, optimization flags, ordered JAR contents and parent manifests. A miss runs `mcj aot --shared --plugin-host host.mcjhost ...`, then loads the resulting DSO locally against the host runtime. The native toolchain cost is paid per miss.

For checks, run the scripts under `tests/aot_plugins/` with a JDK 17+ on `PATH` and `MCJ` pointing at the built compiler.

## Conformance & Benchmarks

### Conformance Suites

| Suite | Result | Details |
|---|---:|---|
| **`mcj aot` Spec Suite** (`tests/aot_spec/run_spec_tests.py`) | **262 / 276 (94.9%)** | `art-core` 56/57 (98.2%), `art-opcodes` 27/28 (96.4%), `openjdk-hotspot` 51/54 (94.4%), `openjdk-lang` 62/64 (96.9%), `openjdk-util` 51/58 (87.9%), **`real-jars` 15/15 (100.0%)** (`gson`, `okio-kotlin`, `asm`, `commons-codec`, `commons-lang3`, `re2j`, `snakeyaml`, `junit4`, Kotlin JAR, modern Java 17–25 `invokedynamic`/records/switches). **0 compile failures, 0 timeouts, 0 SIGSEGVs.** |
| **`mcj-javac` Differential Suite** (`tests/javac/run_javac_tests.py`) | **254 / 261 (97.3%)** | `art-core` 57/57, `art-opcodes` 28/28, `openjdk-lang` 64/64, `openjdk-util` 58/58, `openjdk-hotspot` 47/54 + 14/14 positive & 8/8 negative diagnostic fixtures. |
| **AOT Runtime Unit Suite** (`src/native/runtime/runtime_test.cpp`) | **4,091 (`stw`) & 4,096 (`none`)** | 0 warnings on host Clang (`-O2` + ASan/UBSan) and Android NDK ARM64 Clang (`MCJ_HAS_OPENSSL=0`). |
| **AOT JNI 1.8 Suite** (`tests/aot_jni/run.sh`) | **PASS (`stw`, `none`, ARM64)** | Binary-compatible JNI 1.8 (`JNINativeInterface_` + `JNIInvokeInterface_`) verified against real JDK 17 & NDK r27d ARM64 `<jni.h>` offsets, zero-copy arrays/UTF-16/direct `ByteBuffer`s (`10k × 1 MiB` byte sum: **`2.34 s`** `stw` / **`2.50 s`** `none` vs **`2.87 s`** HotSpot; `1M` `RegisterNatives`: **`57.8–66.4 ms`** vs **`119.2 ms`** HotSpot), `JNI_OnLoad`, pthread attach under `--gc=stw`, closed-world `DefineClass` refusal, and lazy `-ldl` linking (`0` JNI symbols in `CoreTest`). |

### Pure Android Java (11 files, 5,702 LOC -> 53 classes -> verified `classes.dex`)

| Toolchain | Compile `.class` | Emit `.dex` | Total |
|---|---:|---:|---:|
| `javac` (17) + `d8` | 1,297 ms | 1,496 ms | **2,793 ms** |
| **`mcj`** (warm `.mcjidx` cache) | 33.9 ms | 10.9 ms | **44.8 ms (62× faster)** |

### Pure Clang/LLVM IR AOT Compile Speed vs. Legacy C++20 (`572f80c` Baseline, `-j 16`, Zero PCH / Zero `.cpp` Glue)

| Target | Classes (LLVM TUs) | User `tu-cc` (`-O1`, C++20 -> LLVM IR) | Binary Size (`-O3`, C++20 -> LLVM IR) | Warm `.o` Cache (`-O3`) |
|---|---:|---:|---:|---:|
| `CoreTest` | 1 (1 TU) | 411 ms -> **85.5 ms (4.8×)** | 1.98 MB -> **1.76 MB (-11%)** | **~75 ms** |
| `commons-lang3` | 17 (6 TUs) | 344 ms -> **200 ms (1.7×)** | 2.34 MB -> **2.02 MB (-13%)** | **~95 ms** |
| `gson` | 69 (12 TUs) | 618 ms -> **353 ms (1.8×)** | 3.06 MB -> **2.48 MB (-19%)** | **~105 ms** |
| `okio-kotlin` | 118 (24 TUs) | 738 ms -> **455 ms (1.6×)** | 3.92 MB -> **3.20 MB (-18%)** | **~170 ms** |
| `junit4` | 183 (16 TUs) | 672 ms -> **323 ms (2.1×)** | 3.92 MB -> **3.01 MB (-23%)** | **~125 ms** |
| `apksigner.jar` | 265 (58 TUs) | 2,297 ms -> **1,081 ms (2.1×)** | 6.94 MB -> **4.99 MB (-28%)** | **~220 ms** |
| `d8.jar` (`D8`, `-j64`) | 5,506 (324 TUs) | `-O0`: 36.8 s (177 MB) -> **4.9 s (92 MB, 7.5×)** | `-O3`: **11.4 s warm-rt, 65 MB (-63%)** | — |

### AOT Runtime Execution & GC Modes (`-O3`, OpenJDK vs `--gc=stw` vs `--gc=none` TLAB block allocator)

| Workload | OpenJDK JVM | `mcj aot --gc=stw` | `mcj aot --gc=none` |
|---|---:|---:|---:|
| Cold startup (`CoreTest`, 20-run avg) | 33.32 ms | **2.18 ms (15.3× faster)** | **~2 ms** |
| Compute (`fib(40)` + 200M-iter loop) | 590 ms | **387 ms (1.52× faster)** | **387 ms** |
| `GcAllocBench` short (2M objects) | 58.7 ms (67.2 MB) | 665.7 ms (335.7 MB) | **137.1 ms (4.9× vs `stw`, 191.9 MB)** |
| `GcAllocBench` medium (500k objects) | 60.2 ms (82.8 MB) | 215.4 ms (197.3 MB) | **70.2 ms (3.1× vs `stw`, 161.1 MB)** |
| `GcAllocBench` stress (100k arrays) | 101.8 ms (309.2 MB) | 336.7 ms (412.9 MB) | **182.9 ms (1.8× vs `stw`, 405.6 MB)** |

### Android SDK Tool Dogfooding (`mcj aot` Pure LLVM IR on Official SDK JARs)

| SDK Tool JAR | Pure LLVM IR Compile (`-j --gc=none`, warm `rt-lib`) | Native Execution vs. SDK JVM | Status |
|---|---:|---|---|
| **`apksigner.jar`** (`ApkSignerTool`, 265/628 cls, 58 TUs) | **~1.1 s** (`-O1`, **4.8 MB** ELF; `ir-gen=23ms, tu-cc=771ms`) | `verify --verbose` (46.5 MB APK): **0.17 s** (vs 0.37–1.31 s JVM, **2–7× faster**)<br>Default v2+v3+v4 `sign`: **0.51 s** (vs 1.03–3.55 s JVM, **2–6× faster**) | **100% Native** (PKCS#12 & JKS, v1/v2/v3/v4 sign, v2/v3/v4 verify; auto-dogfooded by `mcj build --apk` incl. `--no-java-fallback`) |
| **`d8.jar`** (`D8` 5,517 cls / `R8` 5,991 cls) | **`-O0`: 4.9 s** (`92 MB`); **`-O1`: 10.5 s** (`64 MB`); **`-O3`: 11.4 s** (`65 MB`) | **`D8` bit-for-bit identical SHA-256** vs JVM (`Hello.class` **0.08–0.14 s** vs 0.78–0.84 s, `gson` **0.80 s** vs 1.41 s JVM = **1.76×**, `core-1.13.1` **2.92 s**, 20 `memories` AARs **13.04 s**)<br>**`R8` parity (`--gc=stw` Phase B4 arena + parallel-mark GC)**: `Hello.class` **1.39 s** (`2G`) / **1.75 s** (`100M`, `262 MiB` RSS vs 2.05 s JVM, bit-exact SHA-256), `gson` **5.58 s** (`500M`, `12.6 s` user vs 57.5 s JVM) / **6.44 s** (`100M`, `441 MiB` RSS, exact `120,848 B`), `memories` 20-JAR **17.73 s** (`3G`, 32/32 STW stress + 12/12 ASan bit-exact), `mem120` **46.01 s** (`4G`, `0.89 s` pause vs `11.58 s` B3), full 154-JAR `memories` RSS strictly bounded at **`6.82 GiB`** (vs `>67 GB` `--gc=none` & `13.57 GB` JVM) | **100% Native `D8` & `R8` (small/medium)**; Phase B5 (`vdisp` IC / `McjStackFrame` elision) next for full 154-JAR `memories` `R8` |

### `memories` Android App (46k LOC Kotlin + Jetpack Compose + `kotlinx.serialization` -> 1,703 classes)

Verified on a live Android 16 (API 36 `x86_64`) emulator (`cmd package compile -m verify -f` + launch + UI screenshots):

| Metric | Gradle Debug | `mcj` Debug (Native C++ Multi-DEX) | `mcj` Release (R8 + Resource Shrinking) |
|---|---:|---:|---:|
| **APK Size** (`zipalign -c -P 16 4` + `apksigner verify` OK) | 48.04 MB (15 DEX) | **38.96 MiB** all ABIs / **24.12 MiB** `arm64-v8a` (6 DEX, primary app `classes.dex`, zero `d8`, `v1=false`) | **24.98 MiB** all ABIs / **10.13 MiB** `arm64-v8a` (1 DEX, `-46.7%` `resources.arsc`) |
| **ART `dex2oat` Verification** (`hard / soft / app-lock`) | 0 / 0 / 0 | **0 / 0 / 0** (`2,389 ms`) | **0 / 0 / 0** (`851 ms`) |
| **Emulator Install Time** | 4,084 ms | **2,743–3,480 ms** | **2,801 ms** |
| **Emulator Cold Start** | 2,495 ms | **1,863 ms** | **1,340 ms** |
| Cold library pre-dexing (156 Maven JARs, 40,566 classes, non-transitive `R`) | ~51 s (`d8`) | **5.6–6.0 s** (**~9× faster**, native C++ `mcj dex`, `-97.0%` `R$*` fields) | — |
| Clean build (`--clean`) library DEX via global cache (`~/.cache/mcj/lib-dex/`) | ~51 s (`d8`) | **74–105 ms** (hardlink hit, `--clean-global-cache` purges) | — |
| No-op check (`UP-TO-DATE`) | ~3–5 s | **24.5 ms** | — |
| Incremental app DEX (1,703 classes, 1-file body edit via `dex-cache/` + SHA-NI + parallel writer) | ~6.8 s (`d8`) | **`37.9 ms`** median (**18×** vs `683 ms` prior cold; **`131 ms`** cold incl. cache write; bit-exact SHA-256, `dexdump -d` OK) | — |
| Hot APK repack + zipalign + **native `apksigner`** (`--no-java-fallback`) | ~15–30 s | **898–914 ms** (zero JVM!) | — |
| Release ABI switch / repack (`--release --abi ...`, cached `r8-output.sig`) | ~90–98 s | — | **`1.09–1.24 s`** (**80× faster**, skips R8, bit-identical `classes.dex` & `resources.arsc`) |
| Clean build (`--clean`, warm global `cp-snaps/` + `nos-proj/` key reuse, deterministic `threads=1`) | ~45–60 s | **`15.6–16.3 s`** K2 / **`20.4–21.4 s`** full signed Debug APK (0 rewarm across `--clean`, `R.jar`/`BuildConfig` regen; opt-in `MCJ_K2_BACKEND_THREADS=0`: `12.1 s` K2 / `17.4 s` APK; `-Xbackend-threads` kept off by default due to upstream Kotlin 2.0.21 `@kotlin.Metadata.d1` race) | — |
| 1-file `strings.xml` value-only edit (`R.txt` unchanged -> `kt=0 ms`) | ~10–25 s | **812 ms** (`--no-dex`) / **4.53 s** (`--apk`) — down from `49.7 s` | — |
| 1-file incremental `.kt` edit (Linux `x86_64` `mcj-nos` v3 eager 4-worker `pread64`, default `nos-proj/`) | ~20–40 s | **`997 ms`** wall (`kt=963 ms`, **9.2×** vs `9.19 s` `MCJ_NOS=0`, 1,702/1,702 SHA-256 identical; `70.7 ms` median / `78.3 ms` first pure restore; `MCJ_NOS_PROJECT=0` generic `4.63 s`; CLI `KotlinCoreTest.kt` **`1.01 s`** vs `4.31 s` = **4.2×**) | — |
| 1-file incremental edit -> signed APK (one-shot K2) | 2m 01s | **~6.8 s** | — |

## Known Compatibility Issues

### `mcj aot` (14 / 276 remaining spec gaps)
- **Conservative stack-scanning GC (`--gc=stw`)**: Dead stack/register references can keep a `WeakReference` alive across `System.gc()` (`art-core/072-reachability-fence`). Under `--gc=none`, memory is reclaimed only at process exit (`System.gc()` is a no-op).
- **StrictMath 1-ULP difference**: `StrictMath.atan2` delegates to host glibc `libm` rather than bit-exact `fdlibm` (`art-opcodes/123-inline-execute2`).
- **Dynamic bytecode generation**: Sealed mode refuses reachable `ClassLoader.defineClass` and `SecureClassLoader.defineClass` calls. `MethodHandles.Lookup.defineClass`/`defineHiddenClass` and `Unsafe.defineClass`/`defineAnonymousClass` remain unsupported in either mode (and JNI `DefineClass` is refused at runtime with `UnsupportedOperationException`). Standard third-party JNI 1.8 `.so` libraries (`System.load`/`loadLibrary`, `JNI_OnLoad`, `RegisterNatives`, zero-copy arrays/UTF-16/direct `ByteBuffer`s) **are supported** (`tests/aot_jni/README.md`, pass `--keep` for dependency-only C callbacks). Runtime `MethodHandles.Lookup.findVirtual` / direct `StringConcatFactory.makeConcat*` invocation (`openjdk-hotspot/indy/{FinalVirtualCallFromInterface,StringConcatBasic,StringConcatFactoryRepeatedConstants}`) remain unsupported (compile-time `invokedynamic` lambdas, string concat, record `ObjectMethods`, and Java 21 `SwitchBootstraps` work natively).
- **Unimplemented JDK APIs in the remaining 9 spec tests**: Java serialization (`ObjectOutputStream.writeObject`), `BigDecimal.add(BigDecimal, MathContext)`, `RandomGenerator$JumpableGenerator.of`, and minor collection edge cases (`BitSet/StickySize`, `Collections/NCopies` Java 21 `List.reversed()`, `HashMap/NullKeyAtResize`, `PriorityQueue/{ForgetMeNot,NoNulls}`).
- **Android SDK Java tools (`apksigner.jar`, `d8.jar` `D8`/`R8`)**: `apksigner.jar` runs **natively** for `verify` (v2/v3/v4) and `sign` (v1/v2/v3/v4, PKCS#12 & JKS) via OpenSSL `libcrypto` (auto-fetched & statically built on demand under `~/.cache/mcj/third_party/` when system OpenSSL headers are absent or cross-compiling `--target android-arm64`; legacy v1-only native *verify* needs `Field.getGenericType()` `ParameterizedType` metadata; v1 *signing* works). `d8.jar` **`D8` runs 100% natively** (bit-for-bit identical DEX to SDK JVM `d8` on `Hello`, `mcj-test.jar`, `gson` at `0.80 s` vs `1.41 s` JVM, and `dexdump -f` verified on `androidx.core` / `barcode-scanning` / 20 `memories` AAR JARs). **`R8` runs natively with parity** under the Phase B4 arena + parallel-mark STW GC (`--gc=stw`, tunable via `--mcj-gc-arena=<size>`, optimal `4G` for `memories`-scale `R8`) on `Hello.class` (`1.39 s` at `2G` / `1.75 s` at `100M` vs `2.05 s` JVM, bit-exact SHA-256), `androidx.core-1.13.1` (`3.28 s`), `gson` (`5.58 s` at `500M`, `12.6 s` user vs `57.5 s` JVM), and 20-JAR `memories` (`17.73 s` at `3G`, 32/32 STW stress + 12/12 ASan bit-exact), while full 154-JAR `memories` `R8` (bounded at `6.82 GiB` RSS vs `13.57 GB` JVM, 0 crashes) awaits Phase B5 compiler `vdisp`/`McjStackFrame` speedups to finish faster than JVM R8.

### `mcj-javac` (`src/java/`, 7 / 261 remaining spec gaps)
- **Java 21 JEP 440/441 record/guarded switch patterns** (`Guards`, `NestedDeconstructionPattern`, `NullSwitch`, `Switches` — 4/261).
- **DEX-ready lowering**: Lambdas and string concatenation emit synthetic `$$Lambda$N` classes and `StringBuilder` rather than `invokedynamic` (trading off 3 `indy`-reflection tests in `openjdk-hotspot`).
- **Classfile version**: Defaults to **v49.0** (auto-bumping to v52/v55 with `StackMapTable` for interface `default`/`static`/`private` methods); reflective `Class.isRecord()` / `Class.isSealed()` on HotSpot require v60/v61.
- **External `@Retention`**: Uses a curated lookup table for classpath annotations (same-file `@interface`s read `@Retention` directly).

See [USAGE.md](USAGE.md) for the complete CLI/agent usage reference, [AGENTS.md](AGENTS.md) for architecture details, [QUESTIONS.md](QUESTIONS.md) for open design questions, and [MIGRATE_FROM_GRADLE.md](MIGRATE_FROM_GRADLE.md) for migrating existing Gradle Android projects to `mcj.toml`.
