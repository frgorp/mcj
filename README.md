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
# Or accelerate any stock JUnit 4 / Robolectric CLI runner via mcj-nos + runner/mcj-nos-junit-wrapper.jar (see USAGE.md)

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

### Highlights

All benchmarks compare matched runs on the same Linux `x86_64` machine and are verified SHA-256 bit-exact and/or `dexdump`-clean. CPU-time bars report **`user + sys` CPU-seconds via `/usr/bin/time`** as a proxy for CPU compute energy (lower CPU time reduces CPU energy/power draw; hardware RAPL joules were not separately sampled). Regenerate all SVGs with `python3 scripts/gen_readme_charts.py`.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/charts/aot-wall-time-dark.svg">
  <img src="docs/charts/aot-wall-time-light.svg" alt="Native AOT wall-clock time versus OpenJDK across D8, CustomD8, and R8 benchmarks (lower is better)" width="100%">
</picture>

*Matched SDK tool runs: SDK 35 `D8`/`R8` (`--gc=stw --aot-opt=all`) vs. OpenJDK 17, and SDK 36.1 `CustomD8 chrome_java` (3,708 DEX entries) & `D8 byte-buddy` vs. OpenJDK 23. **Tradeoff note:** full 154-JAR `R8` (`memories`) is omitted above for scale — it currently uses **25% less user CPU** (`479.1 s` vs. `641.9 s`; `500.4 s` vs. `661.7 s` `user + sys`, `−24%`) than OpenJDK 17 while still trailing in wall time (`154.4 s` vs. `70.1 s`).*

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/charts/cpu-savings-dark.svg">
  <img src="docs/charts/cpu-savings-light.svg" alt="CPU time saved by mcj versus baseline in user plus sys CPU-seconds normalized to 100 percent (lower is better)" width="100%">
</picture>

*CPU time (`user + sys`, `/usr/bin/time`) — lower CPU time reduces CPU energy/power draw; hardware RAPL joules were not separately sampled. On `memories` (46k LOC Kotlin + Compose), clamped `mcj-nos` (`-XX:ParallelGCThreads=2 -XX:CICompilerCount=2`, 1-edit incremental upgrade, bounded snapshot pool) cuts hot-edit CPU by `73–75%` vs. unclamped JVM 17 (`9.14 → 2.29 CPU-s` on `MainActivity` at `0.92 s` wall; `17.52 → 4.67 CPU-s` on 697-line `BookClubScreen`), cold-build CPU by `56%` (`292.3 → 127.7 CPU-s`), OS threads `121 → 17`, and hot RSS by `334 MB`.*

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/charts/build-loop-speedup-dark.svg">
  <img src="docs/charts/build-loop-speedup-light.svg" alt="Developer build-loop latency for exact matched pairs normalized to baseline (lower is better)" width="100%">
</picture>

*Exact matched pairs for everyday edit-compile-verify loops: pure Java vs. `javac 17 + d8`, AOT cold startup vs. OpenJDK, `mcj-nos` vs. stock OpenJDK 17 one-shot Kotlin K2, and `mcj-nos pool` `W=8` vs. stateless `mcj-nos` JVM 17.*

### Conformance Suites

| Suite | Result | Details |
|---|---:|---|
| **`mcj aot` Spec Suite** (`tests/aot_spec/run_spec_tests.py`) | **262 / 276 (94.9%)** | `art-core` 56/57 (98.2%), `art-opcodes` 27/28 (96.4%), `openjdk-hotspot` 51/54 (94.4%), `openjdk-lang` 62/64 (96.9%), `openjdk-util` 51/58 (87.9%), **`real-jars` 15/15 (100.0%)** (`gson`, `okio-kotlin`, `asm`, `commons-codec`, `commons-lang3`, `re2j`, `snakeyaml`, `junit4`, Kotlin JAR, modern Java 17–25 `invokedynamic`/records/switches). **0 compile failures, 0 timeouts, 0 SIGSEGVs.** |
| **`mcj-javac` Differential Suite** (`tests/javac/run_javac_tests.py`) | **254 / 261 (97.3%)** | `art-core` 57/57, `art-opcodes` 28/28, `openjdk-lang` 64/64, `openjdk-util` 58/58, `openjdk-hotspot` 47/54 + 14/14 positive & 8/8 negative diagnostic fixtures. |
| **AOT Runtime Unit Suite** (`src/native/runtime/runtime_test.cpp`) | **4,365 (`stw`) & 4,344 (`none`)** | 0 warnings on host Clang (`-O2` + ASan/UBSan) and Android NDK ARM64 Clang (`MCJ_HAS_OPENSSL=0`). |
| **AOT JNI 1.8 Suite** (`tests/aot_jni/run.sh`) | **PASS (`stw`, `none`, ARM64)** | Binary-compatible JNI 1.8 (`JNINativeInterface_` + `JNIInvokeInterface_`) verified against real JDK 17 & NDK r27d ARM64 `<jni.h>` offsets, zero-copy arrays/UTF-16/direct `ByteBuffer`s (`10k × 1 MiB` byte sum: **`2.34 s`** `stw` / **`2.50 s`** `none` vs **`2.87 s`** HotSpot; `1M` `RegisterNatives`: **`57.8–66.4 ms`** vs **`119.2 ms`** HotSpot), `JNI_OnLoad`, pthread attach under `--gc=stw`, closed-world `DefineClass` refusal, and lazy `-ldl` linking (`0` JNI symbols in `CoreTest`). |

<details>
<summary>Detailed benchmark tables (AOT, SDK tools, and <code>memories</code> app)</summary>

#### Pure Android Java (11 files, 5,702 LOC -> 53 classes -> verified `classes.dex`)

| Toolchain | Compile `.class` | Emit `.dex` | Total |
|---|---:|---:|---:|
| `javac` (17) + `d8` | 1,297 ms | 1,496 ms | **2,793 ms** |
| **`mcj`** (warm `.mcjidx` cache) | 33.9 ms | 10.9 ms | **44.8 ms (62× faster)** |

#### AOT Runtime Execution & GC Modes (`-O3`, OpenJDK vs. `--gc=stw` Arena & `--gc=none`)

| Workload | OpenJDK 17 | OpenJDK 23 | `mcj aot --gc=stw` (`100M` arena) | `mcj aot --gc=stw` (`1G` arena) | `mcj aot --gc=none` |
|---|---:|---:|---:|---:|---:|
| Cold startup (`CoreTest`, 20-run avg) | 33.32 ms | — | **2.18 ms (15.3×)** | — | **~2 ms** |
| Compute (`fib(40)` + 200M-iter loop) | 590 ms | — | **387 ms (1.52×)** | — | **387 ms** |
| `GcAllocBench` `short` (2M pairs, 183 MB) | 89.4 ms (`0.134 s` CPU, `77.7 MiB`) | 82.9 ms (`0.124 s` CPU, `80.8 MiB`) | **64.6 ms (1.38×)** (`0.067 s` CPU, `86.2 MiB`, 2 GC) | 71.3 ms (`0.069 s` CPU, `195.9 MiB`, 0 GC) | 117.5 ms (`0.115 s` CPU, `190.3 MiB`) |
| `GcAllocBench` `medium` (500k `int[64]`, 153 MB) | 93.3 ms (`0.129 s` CPU, `117.0 MiB`) | 87.5 ms (`0.135 s` CPU, `109.2 MiB`) | **21.1 ms (4.42×)** (`0.022 s` CPU, `86.2 MiB`, 2 GC) | 27.2 ms (`0.029 s` CPU, `166.1 MiB`, 0 GC) | 75.1 ms (`0.075 s` CPU, `159.4 MiB`) |
| `GcAllocBench` `stress` (100k `int[1024]`, 586 MB) | 136.2 ms (`0.249 s` CPU, `375.2 MiB`) | 145.9 ms (`0.265 s` CPU, `205.7 MiB`) | **48.7 ms (2.80×)** (`0.046 s` CPU, `90.5 MiB`, 7 GC) | 59.2 ms (`0.059 s` CPU, `634.0 MiB`, 0 GC) | 165.2 ms (`0.164 s` CPU, `404.9 MiB`) |

*`GcAllocBench`: 5-run median + 1 warmup (wall-clock, end-to-end process incl. startup; `CPU` = `user + sys`; GC stats collected in a separate `MCJ_GC_STATS=1` pass; speedup multipliers vs. OpenJDK 17). The default `100M` 2 MiB-aligned THP arena wins all three workloads (`0.33–0.69 ms` total STW pause; reusing warm already-faulted pages beats demand-faulting `166–634 MiB` of fresh memory on `~1 MB` live sets, cutting RSS `4.15×` on `stress`). Larger `--mcj-gc-arena` sizes (e.g. `1G`–`4G`) eliminate GC cycles and are ideal for large-live-set tools like `CustomD8` and `R8`.*

#### Android SDK Tool Dogfooding (`mcj aot` on Official SDK JARs vs. OpenJDK)

| SDK Tool JAR | AOT Compile (warm `rt-lib`) | Native Execution vs. OpenJDK | Status |
|---|---:|---|---|
| **`apksigner.jar`** (`ApkSignerTool`, 265/628 cls) | **~1.1 s** (`-O1 --gc=none`, **4.8 MB** ELF) | `verify --verbose` (46.5 MB APK): **0.17 s** (vs 0.37–1.31 s OpenJDK, **2–7× faster**)<br>Default v2+v3+v4 `sign`: **0.51 s** (vs 1.03–3.55 s OpenJDK, **2–6× faster**) | **100% Native** (PKCS#12 & JKS, v1/v2/v3/v4 sign, v2/v3/v4 verify; auto-dogfooded by `mcj build --apk` incl. `--no-java-fallback`) |
| **`d8.jar` / `CustomD8`** (`D8` 5,517 cls / `R8` 5,991 cls) | **`-O0`: 4.9 s** (`92 MB`); **`-O1`: 10.5 s** (`64 MB`); **`-O3`: 11.4 s** (`65–84 MB`) | **`D8` / `CustomD8` (bit-exact SHA-256)**: `D8 gson` (`4G`) **0.34 s** vs `1.53 s` OpenJDK 17 (**4.5×**, `1.39` vs `15.83 CPU-s`, `−91%`); `D8 byte-buddy` SDK 36.1 (1 run) **2.75 s** vs `3.04 s` OpenJDK 23 (**1.11×**, `18.83` vs `27.13 CPU-s`, `−31%`); `D8 byte-buddy` SDK 35 (`100M` / `4G`) **4.72 s** (`458 MiB` RSS) / **3.21 s** vs `4.69 s` OpenJDK 17 (`1,934 MiB` RSS); `CustomD8 chrome_java` (3,708 DEX, `1G`) **3.21 s** vs `3.50 s` OpenJDK 23 C1 (**1.09×**, `4.79` vs `9.03 CPU-s`, `−47%`, `vol_cs` `61.8k → 21.4k`).<br>**`R8` (`--gc=stw --aot-opt=all`, `4G` arena)**: `Hello` **0.81 s** vs `1.93 s` OpenJDK 17 (**2.4×**); `gson` **2.06 s** vs `5.14 s` OpenJDK 17 (**2.5×**, `4.94` vs `61.95 CPU-s`, `−92%`); `mem20` (20 JARs) **6.30 s** vs `10.11 s` OpenJDK 17 (**1.6×**, `16.03` vs `136.15 CPU-s`, `−88%`); `mem120` (120-JAR prefix, expected `rc=1`) **18.89 s** vs `15.79 s` OpenJDK 17; full 154-JAR `mem154` **154.4 s** vs `70.1 s` OpenJDK 17 wall, using **25% less user CPU** (`479.1 s` vs `641.9 s`; `500.4 s` vs `661.7 s` `user + sys`, `−24%`, `7,790 MiB` RSS, `dexdump` OK & SHA-256 bit-exact). | **100% Native `D8` & `R8`**; faster than OpenJDK on small/medium `R8` and `D8`/`CustomD8`, lower CPU on full 154-JAR `R8` (`mem154` wall remains ~2.2× slower than HotSpot C2) |

#### `memories` Android App (46k LOC Kotlin + Jetpack Compose + `kotlinx.serialization` -> 1,703 classes)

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
| Incremental app DEX (1,703 classes, 1-file body edit via `dex-cache/` + SHA-NI + parallel writer) | ~6.8 s (`d8`) | **`37.9 ms`** median (**`131 ms`** cold incl. cache write; bit-exact SHA-256, `dexdump -d` OK) | — |
| Hot APK repack + zipalign + **native `apksigner`** (`--no-java-fallback`) | ~15–30 s | **898–914 ms** (zero JVM!) | — |
| Release ABI switch / repack (`--release --abi ...`, cached `r8-output.sig`) | ~90–98 s | — | **`1.09–1.24 s`** (**80× faster**, skips R8, bit-identical `classes.dex` & `resources.arsc`) |
| Clean build (`--clean`, warm global `cp-snaps/` + `nos-proj/` key reuse, deterministic `threads=1`) | ~45–60 s | **`15.6–16.3 s`** K2 / **`20.4–21.4 s`** full signed Debug APK (0 rewarm across `--clean`, `R.jar`/`BuildConfig` regen; warm-base reuse on a fresh project: **`18.85 s`** vs `37.87 s` stock OpenJDK 17 cold K2, **2.0×**; opt-in `MCJ_K2_BACKEND_THREADS=0`: `12.1 s` K2 / `17.4 s` APK; `-Xbackend-threads` kept off by default due to upstream Kotlin 2.0.21 `@kotlin.Metadata.d1` race) | — |
| 1-file `strings.xml` value-only edit (`R.txt` unchanged -> `kt=0 ms`) | ~10–25 s | **812 ms** (`--no-dex`) / **4.53 s** (`--apk`) | — |
| 1-file incremental `.kt` edit (Linux `x86_64` clamped `mcj-nos`, `gc=2, ci=2`, default `nos-proj/`) | ~20–40 s | **`0.92 s`** wall (`MainActivity`, **10.0×** vs `9.19 s` stock OpenJDK 17 one-shot K2; `2.29` vs `9.14 CPU-s` = **−75% CPU** vs unclamped JVM 17, `121 → 17` OS threads, 1,702/1,702 SHA-256 identical; `BookClubScreen` 697L Compose: `1.93 s`, `4.67` vs `17.52 CPU-s` = **−73% CPU**; `70.7 ms` median pure restore; CLI `KotlinCoreTest.kt` **`1.01 s`** vs `4.31 s` stock OpenJDK 17 = **4.3×**) | — |
| 1-file incremental edit -> signed APK (one-shot K2) | 2m 01s | **~6.8 s** | — |
| 240-job `javac` fan-out (`mcj-nos pool -W 8` vs stateless `mcj-nos` JVM 17) | — | **`1.16 s`** vs `3.50 s` (**3.01×** wall), **`23.1`** vs `59.6 CPU-s` (**−61% CPU**), `1,458` vs `991 MiB` peak RSS, `0` leaked processes | — |

</details>

## Known Compatibility Issues

### `mcj aot` (14 / 276 remaining spec gaps)
- **Conservative stack-scanning GC (`--gc=stw`)**: Dead stack/register references can keep a `WeakReference` alive across `System.gc()` (`art-core/072-reachability-fence`). Under `--gc=none`, memory is reclaimed only at process exit (`System.gc()` is a no-op).
- **StrictMath 1-ULP difference**: `StrictMath.atan2` delegates to host glibc `libm` rather than bit-exact `fdlibm` (`art-opcodes/123-inline-execute2`).
- **Dynamic bytecode generation**: Sealed mode refuses reachable `ClassLoader.defineClass` and `SecureClassLoader.defineClass` calls. `MethodHandles.Lookup.defineClass`/`defineHiddenClass` and `Unsafe.defineClass`/`defineAnonymousClass` remain unsupported in either mode (and JNI `DefineClass` is refused at runtime with `UnsupportedOperationException`). Standard third-party JNI 1.8 `.so` libraries (`System.load`/`loadLibrary`, `JNI_OnLoad`, `RegisterNatives`, zero-copy arrays/UTF-16/direct `ByteBuffer`s) **are supported** (`tests/aot_jni/README.md`, pass `--keep` for dependency-only C callbacks). Runtime `MethodHandles.Lookup.findVirtual` / direct `StringConcatFactory.makeConcat*` invocation (`openjdk-hotspot/indy/{FinalVirtualCallFromInterface,StringConcatBasic,StringConcatFactoryRepeatedConstants}`) remain unsupported (compile-time `invokedynamic` lambdas, string concat, record `ObjectMethods`, and Java 21 `SwitchBootstraps` work natively).
- **Unimplemented JDK APIs in the remaining 9 spec tests**: Java serialization (`ObjectOutputStream.writeObject`), `BigDecimal.add(BigDecimal, MathContext)`, `RandomGenerator$JumpableGenerator.of`, and minor collection edge cases (`BitSet/StickySize`, `Collections/NCopies` Java 21 `List.reversed()`, `HashMap/NullKeyAtResize`, `PriorityQueue/{ForgetMeNot,NoNulls}`).
- **Android SDK Java tools (`apksigner.jar`, `d8.jar` `D8`/`R8`)**: `apksigner.jar` runs **natively** for `verify` (v2/v3/v4) and `sign` (v1/v2/v3/v4, PKCS#12 & JKS) via OpenSSL `libcrypto` (auto-fetched & statically built on demand under `~/.cache/mcj/third_party/` when system OpenSSL headers are absent or cross-compiling `--target android-arm64`; legacy v1-only native *verify* needs `Field.getGenericType()` `ParameterizedType` metadata; v1 *signing* works). `d8.jar` **`D8` / `CustomD8` runs 100% natively** (bit-for-bit identical DEX to OpenJDK on `gson` at `0.34 s` vs `1.53 s` OpenJDK 17, `byte-buddy` at `2.75 s` vs `3.04 s` OpenJDK 23, and Chromium `chrome_java.dex.jar` 3,708-DEX merge at `3.21 s` vs `3.50 s` OpenJDK 23 C1 with `61.8k → 21.4k` `vol_cs`). **`R8` runs natively with parity** (`--gc=stw --aot-opt=all`, tunable via `--mcj-gc-arena=<size>`, optimal `4G` for `memories`-scale `R8`) on `Hello` (`0.81 s` vs `1.93 s` OpenJDK 17), `gson` (`2.06 s` vs `5.14 s`), and `mem20` (`6.30 s` vs `10.11 s`); `mem120` takes `18.89 s` vs `15.79 s`, and full 154-JAR `memories` `R8` (`mem154`) finishes bit-exact (`7,790 MiB` RSS, `479.1 s` vs `641.9 s` user CPU = `−25%`) while still trailing HotSpot C2 in wall time (`154.4 s` vs `70.1 s`).

### `mcj-javac` (`src/java/`, 7 / 261 remaining spec gaps)
- **Java 21 JEP 440/441 record/guarded switch patterns** (`Guards`, `NestedDeconstructionPattern`, `NullSwitch`, `Switches` — 4/261).
- **DEX-ready lowering**: Lambdas and string concatenation emit synthetic `$$Lambda$N` classes and `StringBuilder` rather than `invokedynamic` (trading off 3 `indy`-reflection tests in `openjdk-hotspot`).
- **Classfile version**: Defaults to **v49.0** (auto-bumping to v52/v55 with `StackMapTable` for interface `default`/`static`/`private` methods); reflective `Class.isRecord()` / `Class.isSealed()` on HotSpot require v60/v61.
- **External `@Retention`**: Uses a curated lookup table for classpath annotations (same-file `@interface`s read `@Retention` directly).

See [USAGE.md](USAGE.md) for the complete CLI/agent usage reference, [AGENTS.md](AGENTS.md) for architecture details, [QUESTIONS.md](QUESTIONS.md) for open design questions, and [MIGRATE_FROM_GRADLE.md](MIGRATE_FROM_GRADLE.md) for migrating existing Gradle Android projects to `mcj.toml`.
