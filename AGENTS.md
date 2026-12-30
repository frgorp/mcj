# AGENTS.md — mcj (my crappy javac)

## Mission

`mcj` is an ultra-fast, native C++20 **Android-targeted Java & Kotlin compiler** that emits **both** standard JVM `.class` files and **Android `.dex` (`classes.dex`) directly** (bypassing Gradle, AGP, `javac`, and `d8`) so AI agents and developers can iterate and package Android apps dramatically faster.

- **Target platform:** Android only (ART / Dalvik DEX v035+, Android SDK `android.jar`).
- **Primary goal:** Raw wall-clock speed (milliseconds for Java, ~1s hot incremental builds for 46k-LOC Jetpack Compose Kotlin apps) for agent edit-compile-verify loops and fast Android APK packaging.
- **Implementation language:** Zero-dependency **C++20** (`g++`/`clang++` + `zlib` + `pthreads`) plus a lightweight one-shot JVM runner (`runner/McjKotlinRunner.java`, prebuilt `runner/mcj-kotlin-runner.jar`) for full Kotlin K2 + Jetpack Compose + `kotlinx.serialization` compilation (no persistent background daemon or sockets).

---

## Current Status (v0.4 — 100% Standalone Gradle-Free Android Toolchain)

Working right now:
- **Declarative `mcj.toml`, `.env` -> `BuildConfig.java`, & Version Stamping (`src/android/mcj_toml.h/.cpp`)**: Parses `mcj.toml` (`[project]`, `[sources]`, `[release]`, `[packaging]`, `[build_config]`, `[repositories]`, `[dependencies]`, `[debug_dependencies]`, `[test_dependencies]`), resolves `.env` / shell env secrets into `BuildConfig.java` without echoing secrets, and supports monotonic `--bump-version` / `--version-code` / `--version-name` stamping.
- **Native Maven / Gradle Module Metadata Resolver (`src/android/maven_resolver.h/.cpp`)**: Resolves BOMs, `.module` JSON (`available-at` Android variants, `dependencyConstraints`), and `.pom` XML recursively from Google Maven & Maven Central into `~/.cache/mcj/maven/` (with read-only `~/.gradle/caches/` reuse, highest-version conflict resolution, reachability pruning, `<1 ms` offline lockfiles, and automatic Kotlin K2 toolchain downloads).
- **Standalone `aapt2`, Manifest Merger, Fresh APK Packager & Release R8 (`src/android/android_packager.h/.cpp`)**: Incremental `aapt2 compile` + `aapt2 link`, AAR `AndroidManifest.xml` merging (`tools:node="remove"`, `${applicationId}`, relative component expansion, shared-component `<meta-data>` merging for Firebase/AndroidX), native `mcj` `R.java` -> `R.jar`, cached library multi-DEX, fresh debug APK packaging (`1.29 s` hot rebuild), `--release` R8 shrinking (`com.android.tools.r8.R8`), and custom release keystore signing.
- **Unit Test & Robolectric/Roborazzi Runner (`src/android/test_runner.h/.cpp`, `runner/McjJUnitRunner.java`)**: `mcj test <project-dir> [--filter <pat>] [-Dkey=value ...]` compiles `app/src/test` with `-Xfriend-paths`, stages Robolectric `test_config.properties` + local `android-all-instrumented`, and runs JUnit 4 / Compose UI / Roborazzi tests (**245/245 tests in `memories` passed in 17.6 s**).
- **Static Android Lint (`src/android/lint_runner.h/.cpp`)**: `mcj lint <project-dir>` runs fast native manifest/SDK/resource/security/BuildConfig static checks (`43 ms` on `memories`) with optional `--sdk-lint` delegation.
- **Parallel Classpath Indexer (`src/classpath/`)**: Reads `.jar`, `.aar` (`classes.jar` + `libs/*.jar`), `.jmod` (`java.base.jmod`), and `.class` dirs across all CPU cores, caching parsed class summaries into binary `.mcjidx` files (`$MCJ_CACHE_DIR` / `~/.cache/mcj` / `/tmp/mcj-cache`).
- **Native Java Frontend & Type Checker (`src/java/`)**: Multi-threaded lexer, recursive-descent parser, semantic analyzer, generics erasure, overload & varargs resolution, constant folding, inner/nested/anonymous classes (with `this$0` & captured `val$...`), enums, records, and **lambda/method-reference desugaring into synthetic classes** (Android DEX-ready without `LambdaMetafactory`).
- **JVM `.class` Bytecode Emitter (`src/java/codegen.cpp`)**: Constant pool deduplication, full JVM instruction emission, `LineNumberTable`, `SourceFile`, `ConstantValue`, exception tables, classfile v49.0 (passes `java -Xverify:all` and `d8`).
- **Multi-Threaded Native Android `.dex` Emitter (`src/dex/`)**: Parallel JVM-bytecode-to-Dalvik-register translator (tight `max_stack_seen` register sizing, `tableswitch`, `lookupswitch`, `wide`, `dup*`) + canonical DEX v035 writer (exact unsigned MUTF-8/UTF-16 sorted `string_ids`, `type_ids`, `proto_ids`, `field_ids`, `method_ids`, topologically sorted `class_defs`, `static_values_off` `encoded_array_item`s, full class/field/method/parameter `annotations_directory_item`s, disjoint `try_item` splitting, SHA-1 signature, Adler-32 checksum). Passes Android's official `dexdump -d` across all 1,703 classes of `memories`.
- **Native C++ Kotlin Frontend (`src/kotlin/kt_frontend.cpp`)**: Parses plain `.kt` files directly in C++ (`data class`, `object`, `enum class`, `interface`, primary constructors, `when`, ranges `1..5`/`until`, string templates `"$x=${a+b}"`, Elvis `?:`, safe calls `?.`, top-level `fun main()`) and lowers into `mcj`'s AST for **~20 ms zero-JVM** `.class` + `.dex` compilation (including mixed `.kt` + `.java` batches). Automatically hands off to the one-shot Kotlin K2 runner if a `.kt` file uses `@Composable`, `@Serializable`, `suspend`, `sealed`, `by`, etc.
- **Android Kotlin+Compose Project Builder (`src/android/project_builder.cpp`) & One-Shot K2 Runner (`runner/McjKotlinRunner.java`, `runner/mcj-kotlin-runner.jar`)**:
  - Bundles pre-compiled `runner/mcj-kotlin-runner.jar` so zero `javac`/JDK is required on target machines.
  - Supports `--apk <out.apk>` to strip old app DEX shards, renumber library DEXes, inject freshly compiled `mcj` `classes.dex`, `zipalign`, and sign via `apksigner` (~0.8 s APK repack).
  - Parses AGP's `dependencies.pb` natively in C++ to resolve the full JAR/AAR compile classpath in ~1 ms without invoking Gradle.
  - Compiles `.java` files (`BuildConfig.java`, etc.) natively in C++.
  - Invokes a clean one-shot Kotlin 2.0.21 K2 runner (`McjKotlinRunner`) embedding `kotlin-build-tools-api` (`CompilationService`) + Compose + Serialization plugins with disk-backed incremental caches, `assureNoClasspathSnapshotsChanges(true)`, and `-Xstring-concat=inline -Xlambdas=class -Xsam-conversions=class` (zero `invokedynamic` -> direct native `mcj dex`!), exiting immediately after compiling with no lingering background daemon.
  - Uses native parallel FNV-1a file hashing to feed exact `SourcesChanges.Known(modified, removed)` deltas in ~3 ms.
- **AOT Native Machine-Code Compiler (`src/native/aot_compiler.{h,cpp}`, `src/native/aot_llvm*.{h,cpp}`, `src/native/aot_verifier.{h,cpp}`)**: Designed for **short-lived CLI / build-tool applications** under a **strictly sealed (closed) world**. Ahead-of-time compiles JVM `.class` bytecode (from `.java`, `.kt`, `.class`, or `.jar`) directly into **opaque-pointer Clang/LLVM IR (`.ll`)** (zero generated `.cpp` glue) linked against a cached `libmcj_rt.a` runtime, with compile-time JVMS §4.10 Pass 3 bytecode verification, compile-time refusal of RTA-reachable dynamic classloading/proxy APIs (`ClassLoader.defineClass`, `MethodHandles.Lookup.defineClass`/`defineHiddenClass`, `Unsafe.defineClass`, `Proxy.newProxyInstance`/`getProxyClass`), and simple short-lived-process GC (`--gc=stw` conservative mark-sweep or `--gc=none` lock-free TLAB block allocator, no concurrent/generational GC or JIT tiering). Compiles via host Clang/LLVM (`x86_64`) or Android NDK r27d `aarch64-linux-android26-clang` (`--target android-arm64`, PIE ELF or `.so`), fetching static OpenSSL 3.5.10 on demand when crypto APIs are referenced.
- **CLI (`src/main.cpp`)**: `javac`-compatible flags (`-d`, `-cp`, `@argfile`), `--dex`, `--dex-only`, `--native`, `--target`, `--shared`, `--emit-llvm`, `--keep-ir`, `--gc=stw|none`, `--stats`, `mcj dex` (with automatic multi-DEX splitting), `mcj aot`, and `mcj build <android-project-dir>` (`--clean`, `--clean-global-cache`, `--no-java-fallback`).

### Measured Benchmarks (v0.3)

1. **Pure Android Java** — 11 files (SDL2 Android + `memories`/`classicmaclauncher` `BuildConfig.java`, 5,702 LOC -> 53 classes -> `classes.dex`, `dexdump` verified):
   - `javac -source 17 -target 17` (1,297 ms) + `d8` (1,496 ms) = **2,793 ms**
   - **`mcj`** (`.class` + `.dex`, warm `.mcjidx` cache) = **44.8–59.7 ms** (**~50–62× faster**)
2. **Native C++ Plain Kotlin (`.kt`)** — `KotlinCoreTest.kt` (`data class`, `object`, `enum class`, `when`, ranges, string templates, Elvis `?:` -> 4 classes + `classes.dex`, `java -Xverify:all` + `dexdump -d` verified):
   - **`mcj`** (zero JVM!) = **20.3 ms** (`parse=0.14 ms, sema=0.09 ms, emit=0.95 ms, dex=0.57 ms`)
3. **`memories`** (Android Kotlin + Jetpack Compose + `kotlinx.serialization` + Coroutines, 53 `.kt` + 1 `.java`, 46k LOC -> **1,703 classes**, 3.0 MB `classes.dex`, `dexdump -d` + `apksigner verify` OK):
   - No-op incremental check: **4.1 ms**
   - Hot 1-file incremental edit (`--no-dex`): **1.05 s**
   - Hot 1-file incremental edit (+ full 1,703-class `classes.dex`): **1.96 s** (native DEX: **464 ms**, smaller than `d8`'s 3.2 MB / 6,813 ms!)
   - Hot 1-file incremental edit → signed sideloadable `./memories.apk` (`make apk` / `mcj build --apk`): **2.62 s** (vs Gradle `make apk`: **2m 01s** — **46× faster**)
4. **`classicmaclauncher`** (Android Kotlin + Compose, 20 `.kt` + 1 `.java` -> **366 classes**, 574 KB `classes.dex`, `dexdump` verified):
   - Clean build: **11.3 s** (native DEX: **63.6 ms**)
5. **AOT Native Compilation (`mcj aot -O3` vs OpenJDK JVM)**:
   - Cold startup (`CoreTest`, 20-run avg): **2.18 ms** native ELF (29 KB) vs **33.32 ms** JVM (**15.3× faster**)
   - Compute (`fib(40)` + 200M-iter loop): **387 ms** native ELF vs **590 ms** HotSpot C2 (**1.52× faster**, zero JVM)
   - Android ARM64 cross-compile (`--target android-arm64`): **62 KB** PIE executable / `.so` exporting `mcj_aot_main` via NDK Clang++

---

## Reference GitHub Projects (frgorp)

All real-world target projects owned by `frgorp` that use Java and/or Kotlin for Android. Agents working on `mcj` should clone/reference these repositories to expand language coverage, test compilation, and benchmark iteration speed:

| Repository | URL | Stack & Java/Kotlin Usage | Status in `mcj` |
|---|---|---|---|
| **memories** | `https://github.com/frgorp/memories` | **Android Kotlin + Jetpack Compose + `kotlinx.serialization` + Coroutines** (~46k LOC `.kt`, generated `BuildConfig.java`, Android SDK 35). | **Compiles end-to-end!** (`mcj build ../memories` -> 1,702 classes + verified 3.02 MB `classes.dex`; 1.13s hot incremental edit). |
| **classicmaclauncher** | `https://github.com/frgorp/classicmaclauncher` | **Android Kotlin + Jetpack Compose** (~5k LOC `.kt`, generated `BuildConfig.java`, Android SDK 35). | **Compiles end-to-end!** (`mcj build ../classicmaclauncher` -> 366 classes + verified 574 KB `classes.dex`). |
| **classicmac** | `https://github.com/frgorp/classicmac` | **SDL2 Android Java sources** (`org.libsdl.app.*`: 9 files, 5,664 LOC). | **Compiles natively in C++!** (53 classes + verified `classes.dex` in ~45 ms). |
| **mulingo** | `https://github.com/frgorp/mulingo` | **Android Java + Kotlin (Godot/Flutter Android plugins)**: `MulingoAndroidAuthPlugin.java`, `GodotApp.java`, `GeneratedPluginRegistrant.java`, `MainActivity.kt`, `BuildConfig.java`. | **Next target (P1)** — test compiling with Godot/AndroidX AAR classpath. |
| **penpal** | `https://github.com/frgorp/penpal` | **React Native Android** (`ReactNativeApplicationEntryPoint.java`, `PackageList.java`, `BuildConfig.java`). | **Secondary target (P2)**. |

---

## Build & Test Instructions

### Prerequisites
- C++20 compiler (`g++ >= 11` or `clang++ >= 14`), `cmake >= 3.16`, `zlib1g-dev`, `pthreads`
- JRE/JDK 17–25 (for one-shot Kotlin K2 compilation & JVM validation tests)
- Android SDK (`$ANDROID_HOME`) with `platforms/android-*/android.jar` and `build-tools/*/dexdump`
- For `mcj build <android-project>`: the project should have been built once with Gradle so `dependencies.pb`, `R.jar`, and `~/.gradle/caches` are populated (next roadmap item removes that prerequisite via direct Maven/Gradle resolution + `aapt2`).

### Build & Drop-In JDK Packaging
```bash
make build           # CMake Release build -> build/mcj
make test            # Run all 6 validation tests (including memories & mcj-jdk drop-in)
make jdk             # Package drop-in JDK overlay -> dist/mcj-jdk/
make tarball         # Package distributable dist/mcj-jdk-linux-<arch>.tar.gz
make install         # Install to ~/.local/share/mcj-jdk & ~/.local/bin/mcj
```

Activate drop-in `JAVA_HOME`:
```bash
source dist/mcj-jdk/env.sh
# Env knobs for bin/javac shim:
#   MCJ_STRICT=1   fail instead of falling back to javac.real
#   MCJ_VERBOSE=1  log mcj timing & fallback decisions
#   MCJ_BYPASS=1   bypass mcj and call javac.real directly
# Gradle init script:
#   ./gradlew -I "$JAVA_HOME/gradle/mcj-init.gradle" <tasks>
```

### Fast Iteration on `memories` / `classicmaclauncher`
```bash
./build/mcj build /path/to/memories --no-dex                     # fast incremental type-check + compile
./build/mcj build /path/to/memories                              # fast incremental compile + classes.dex
./build/mcj build /path/to/memories --apk /path/to/memories.apk  # fast incremental compile + signed APK
```

---

## Roadmap for Next Agents / Machines

1. **P0 — Fast APK Repack (`mcj build --apk`) & Runtime Verification on Android**:
   - Patch newly emitted `classes.dex` directly into the cached debug APK (replacing app dex entry), run `zipalign` + `apksigner` (~0.3s total), and install/smoke-test `memories` on an Android device/emulator!
   - Support incremental DEX merging (only re-translate modified `.class` files + merge DEX tables) to push the ~400 ms DEX step under 50 ms.
   - Emit `RuntimeVisibleAnnotations` directly in `src/java/codegen.cpp` for Java-compiled annotations (e.g. `@UsedByGodot`, `@Test`) so pure-Java builds carry annotations into `.class` and `.dex` too.
2. **P1 — Standalone Android Build (Zero Prior Gradle Run)**:
   - Run `aapt2 compile` + `aapt2 link` natively from `mcj build` when `R.jar` is missing or `res/` changed.
   - Generate `BuildConfig.java` directly from `app/build.gradle.kts` + `.env`.
   - Support unit test compilation (`app/src/test`) for fast `mcj test` agent loops!
3. **P1 — Native C++ Plain-Kotlin Frontend + DEX Hardening**:
   - Native C++ frontend (`src/kotlin/`) for plain `.kt` files without Compose/Serialization plugins (~5 ms compile).
   - Add `invokedynamic` lowering (`StringConcatFactory` & `LambdaMetafactory`) in `class_to_dex.cpp` for externally compiled Java 17 `.class`/`.jar` files.
   - Handle `multianewarray` (0xC5) in `class_to_dex.cpp` and multi-DEX splitting (`classes.dex`, `classes2.dex`, ...) when IDs exceed 65,536.
   - Compile `mulingo`'s Java files (`MulingoAndroidAuthPlugin.java`, `GodotApp.java`, `GeneratedPluginRegistrant.java`) in CI/tests.
4. **P2 — Perf Polish**:
   - Bump-arena allocator for Java AST + `mmap` for `.mcjidx` classpath cache.
   - Add negative diagnostic tests (syntax/type errors with crisp `file:line:col`).

---

## Codebase Layout

```text
mcj/
├── CMakeLists.txt
├── AGENTS.md
├── FEATURE_REQUESTS.md
├── MIGRATE_FROM_GRADLE.md
├── README.md
├── runner/
│   ├── McjKotlinRunner.java       # One-shot K2 + Compose + Serialization incremental runner
│   └── mcj-kotlin-runner.jar      # Prebuilt Java 17 runner JAR (no javac required)
├── src/
│   ├── main.cpp                   # CLI driver (mcj, mcj build, mcj dex)
│   ├── common/
│   │   ├── util.h / util.cpp      # Fast I/O, FNV-1a, Adler-32, Android SDK detection, parallel_for
│   │   └── sha1.cpp               # Built-in SHA-1 for DEX header signature
│   ├── classpath/
│   │   ├── zip_reader.h / .cpp    # Parallel-safe ZIP/JAR/AAR/JMOD reader (zlib)
│   │   ├── class_reader.h / .cpp  # Fast summary parser + full .class bytecode parser
│   │   └── classpath.h / .cpp     # Classpath index + binary .mcjidx disk cache
│   ├── java/
│   │   ├── lexer.h / .cpp         # Zero-copy Java lexer
│   │   ├── ast.h                  # Java AST
│   │   ├── parser.h / .cpp        # Recursive-descent Java 8–17 parser
│   │   ├── sema.h / .cpp          # Type resolution, overload resolution, anon/lambda lowering
│   │   └── codegen.h / .cpp       # JVM .class bytecode emitter
│   ├── dex/
│   │   ├── dex_writer.h / .cpp    # Canonical Android DEX v035 binary writer
│   │   └── class_to_dex.h / .cpp  # Parallel JVM stack bytecode -> Dalvik register translator
│   ├── kotlin/
│   │   ├── kt_frontend.h / .cpp   # Native C++ plain-Kotlin frontend
│   │   └── kotlin_runner.h / .cpp # Kotlin toolchain discovery + one-shot K2 runner invoker
│   ├── native/
│   │   └── aot_compiler.h / .cpp  # JVM bytecode -> native C++20/ELF/ARM64 AOT compiler + runtime
│   └── android/
│       └── project_builder.h/.cpp # dependencies.pb parser, incremental hashing, Android build pipeline
└── tests/
    ├── run_tests.sh               # End-to-end validation test runner (8 suites incl. AOT)
    └── fixtures/
        ├── CoreTest.java
        ├── KotlinCoreTest.kt
        ├── OopAndLambdaTest.java
        └── SampleAndroidActivity.java
```
