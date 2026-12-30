# AGENTS.md — mcj (my crappy javac)

## Mission

`mcj` is an ultra-fast, native **Android-targeted Java (and future Kotlin) compiler** that emits **both** standard JVM `.class` files and **Android `.dex` (`classes.dex`) directly** (bypassing both `javac` and `d8`) so AI agents and developers can iterate and package Android apps dramatically faster.

- **Target platform:** Android only (ART / Dalvik DEX v035+, Android SDK `android.jar`).
- **Primary goal:** Raw wall-clock speed (milliseconds instead of seconds) for agent edit-compile-verify loops and fast Android APK packaging.
- **Language note:** v0.1 is implemented in zero-dependency **C++20** (`g++ 14` + `zlib` + `pthreads`) because `rustc`/`cargo` was not preinstalled on the initial machine. A port to **Rust** (or hybrid/LLVM-IR backend) is explicitly welcome if a contributor machine has the Rust toolchain and wants safer ADTs, `rayon`, and `cargo test`.

---

## Current Status (v0.1)

Working right now:
- **Parallel Classpath Indexer (`src/classpath/`)**: Reads `.jar`, `.aar` (`classes.jar` + `libs/*.jar`), `.jmod` (`java.base.jmod`), and `.class` dirs across all CPU cores, caching parsed class summaries into binary `.mcjidx` files (`$MCJ_CACHE_DIR` / `~/.cache/mcj` / `/tmp/mcj-cache`).
- **Native Java Frontend & Type Checker (`src/java/`)**: Multi-threaded lexer, recursive-descent parser, semantic analyzer, generics erasure, overload & varargs resolution, constant folding, inner/nested/anonymous classes (with `this$0` & captured `val$...`), enums, records, and **lambda/method-reference desugaring into synthetic classes** (Android DEX-ready without `LambdaMetafactory`!).
- **JVM `.class` Bytecode Emitter (`src/java/codegen.cpp`)**: Constant pool deduplication, full JVM instruction emission, `LineNumberTable`, `SourceFile`, `ConstantValue`, exception tables, classfile v49.0 (passes `java -Xverify:all` and `d8`).
- **Native Android `.dex` Emitter (`src/dex/`)**: Direct JVM-bytecode-to-Dalvik-register translator + canonical DEX v035 writer (sorted `string_ids`, `type_ids`, `proto_ids`, `field_ids`, `method_ids`, topologically sorted `class_defs`, disjoint `try_item` splitting, SHA-1 signature, Adler-32 checksum). Passes Android's official `dexdump -f`.
- **CLI (`src/main.cpp`)**: `javac`-compatible flags (`-d`, `-cp`, `@argfile`), `--android-sdk`, `--api`, `--dex`, `--dex-only`, `--stats`, and standalone `mcj dex <inputs> -o classes.dex`.

Measured v0.1 benchmark on 11 real Android Java files (5,702 LOC -> 53 classes -> `classes.dex`, verified with `dexdump`):
- `javac -source 17 -target 17` (1,297 ms) + `d8` (1,496 ms) = **2,793 ms**
- `mcj` (`.class` + `.dex` combined, warm `.mcjidx` cache) = **44.8 ms** (**62x faster**)

---

## Reference GitHub Projects (frgorp)

All real-world target projects owned by `frgorp` that use Java and/or Kotlin for Android. Agents working on `mcj` should clone/reference these repositories to expand language coverage, test compilation, and benchmark iteration speed:

| Repository | URL | Stack & Java/Kotlin Usage | Priority for `mcj` |
|---|---|---|---|
| **memories** | `https://github.com/frgorp/memories` | **Android Kotlin + Jetpack Compose + `kotlinx.serialization` + Coroutines** (~46k LOC `.kt`, generated `BuildConfig.java`, Android SDK 35, Gradle 8.7). | **P0** — Primary target! Requires Kotlin support (native frontend for plain `.kt` + persistent hot K2/Compose/Serialization daemon `mcjd` + fast DEX/APK repack). |
| **classicmaclauncher** | `https://github.com/frgorp/classicmaclauncher` | **Android Kotlin + Jetpack Compose** (~5k LOC `.kt`, generated `BuildConfig.java`, Android SDK 35). | **P0** — Smaller Compose Android app; great fast-iteration testbed before scaling to `memories`. |
| **mulingo** | `https://github.com/frgorp/mulingo` | **Android Java + Kotlin (Godot/Flutter Android plugins)**: `MulingoAndroidAuthPlugin.java` (AndroidX Credentials + Godot plugin, 371 LOC), `GodotApp.java`, `GeneratedPluginRegistrant.java`, `MainActivity.kt`, `BuildConfig.java`. | **P1** — Great real-world Android Java + AAR dependency testbed. |
| **classicmac** | `https://github.com/frgorp/classicmac` | **SDL2 Android Java sources** (`org.libsdl.app.*`: 9 files, 5,664 LOC: `SDLActivity.java`, `HIDDeviceManager.java`, `SDLAudioManager.java`, `SDLSurface.java`, `HIDDeviceBLESteamController.java`, `SDLControllerManager.java`, `HIDDeviceUSB.java`, `SDL.java`, `HIDDevice.java`). | **P1** — Already compiles to 53 classes + verified `classes.dex` in ~45 ms in v0.1! Use as regression + runtime verification benchmark. |
| **penpal** | `https://github.com/frgorp/penpal` | **React Native Android** (generated Java entrypoints: `ReactNativeApplicationEntryPoint.java`, `PackageList.java`, `BuildConfig.java`). | **P2** — Good secondary check for React Native autolinking Java files. |

---

## Build & Test Instructions

### Prerequisites
- C++20 compiler (`g++ >= 11` or `clang++ >= 14`)
- `cmake >= 3.16`, `zlib` (`zlib1g-dev`), `pthreads`
- JDK (for JVM validation tests with `java -Xverify:all` and `javap`)
- Android SDK (`$ANDROID_HOME`) with `platforms/android-*/android.jar` and `build-tools/*/dexdump`

### Build
```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
```

### Run Validation Tests
```bash
./tests/run_tests.sh
```
Tests verify:
1. `CoreTest.java`: primitives, loops, arrays, for-each, recursion, int & String `switch`, `long`/`double`, `try/catch/finally` -> `java -Xverify:all` execution + `dexdump -f`.
2. `OopAndLambdaTest.java`: interfaces, enums (`values()` + switch), generics, autoboxing, anonymous classes capturing locals & outer `this`, desugared lambdas -> `java -Xverify:all` execution + `dexdump -f`.
3. `SampleAndroidActivity.java`: Android SDK `Activity`, `Bundle`, `Build.VERSION.SDK_INT`, `Log`, `View.OnClickListener` (anon + lambda) -> `javap` + `dexdump -f`.
4. `mcj dex`: standalone `.class` -> `.dex` merging -> `dexdump -f`.

### Quick Benchmark Against Workspace SDL2 Android Java
```bash
./build/mcj --stats -d /tmp/mcj-sdl --dex /tmp/mcj-sdl/classes.dex \
  /path/to/sdl2/android-project/app/src/main/java/org/libsdl/app/*.java
```

---

## Roadmap for Next Agents / Machines

1. **P0 — Kotlin Support for `memories` and `classicmaclauncher`**:
   - **Native fast-path** (`src/kotlin/`): parse & emit `.class`/`.dex` directly for plain `.kt` files (data classes, objects, top-level functions, null safety, `when`, string templates) with zero JVM startup.
   - **Persistent Hot K2 Daemon (`mcjd`)**: for projects using `@Composable`, `@Serializable`, and `suspend fun` (`memories` has 100 `@Composable`, 41 `@Serializable`, 179 `suspend fun`), run a persistent Unix-socket daemon embedding `kotlin-compiler-embeddable` + Compose & Serialization compiler plugins with incremental file hashing and cached classpath — completely bypassing Gradle/AGP startup!
   - **Fast DEX & APK repack (`mcj build <android-project>`)**: auto-extract/cache compile classpath from Gradle intermediates (`R.jar`, AARs, `android.jar`), compile changed `.java` natively, compile changed `.kt` via `mcjd`, run native `mcj dex`, and patch `classes.dex` into the APK + `zipalign` + `apksigner`.
2. **P1 — Bytecode & DEX Hardening**:
   - Run full `dexdump -d` disassembly + ART/Dalvik runtime execution tests (e.g. Android emulator or `dalvikvm` if available) on compiled classes.
   - Add `invokedynamic` lowering in `class_to_dex.cpp` (`StringConcatFactory` & `LambdaMetafactory`) so `mcj dex` can convert arbitrary `javac`/`kotlinc`-emitted Java 17 `.class`/`.jar` files directly to `.dex` (including Kotlin outputs from `memories`!).
   - Handle `wide` opcodes, `dup_x2`, `dup2_x1`, `dup2_x2`, `multianewarray`, `tableswitch`, and `static_values_off` (`encoded_array_item`) in `dex_writer.cpp`/`class_to_dex.cpp`.
   - Support multi-DEX splitting (`classes.dex`, `classes2.dex`, ...) when method/field/type IDs exceed 65,536.
   - Emit `StackMapTable` for optional Java 8+ (major v52+) output mode alongside v49.
   - Add proper `RuntimeVisibleAnnotations` / `RuntimeInvisibleAnnotations` emission in both `.class` and `.dex` (needed by reflection frameworks, Godot `@UsedByGodot`, JUnit `@Test`, etc.).
3. **P1 — Real-World Java Coverage**:
   - Compile `mulingo`'s `MulingoAndroidAuthPlugin.java`, `GodotApp.java`, `GeneratedPluginRegistrant.java` with their AAR/JAR classpath and verify in CI/tests.
   - Add negative/diagnostic tests (syntax errors, type mismatches, missing symbols with crisp file:line:col errors).
4. **Optional — Rust Rewrite**:
   - If moving to Rust on a machine with `cargo`, keep the exact same modular layout (`classpath`, `java`, `kotlin`, `dex`, `android`) and keep `./tests/run_tests.sh` green as the behavioral contract.

---

## Codebase Layout

```text
mcj/
├── CMakeLists.txt
├── AGENTS.md
├── README.md
├── src/
│   ├── main.cpp                   # CLI driver (mcj & mcj dex)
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
│   └── dex/
│       ├── dex_writer.h / .cpp    # Canonical Android DEX v035 binary writer
│       └── class_to_dex.h / .cpp  # JVM stack bytecode -> Dalvik register translator
└── tests/
    ├── run_tests.sh               # End-to-end validation test runner
    └── fixtures/
        ├── CoreTest.java
        ├── OopAndLambdaTest.java
        └── SampleAndroidActivity.java
```
