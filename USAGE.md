# Using `mcj` — Quick-Start & Reference for AI Agents

> **AI-Authored & Experimental Disclaimer**
>
> `mcj` and its documentation were substantially authored with AI assistance and are experimental. Review generated artifacts and verify builds, tests, and signatures before relying on them for critical or production workflows.

This guide is written for **AI agents** working in repositories built with or targeting `mcj`. Every flag, default, environment variable, and cache path below matches the actual CLI (`mcj v0.4.0`).

For migrating an existing Gradle Android project to `mcj.toml`, see [`MIGRATE_FROM_GRADLE.md`](MIGRATE_FROM_GRADLE.md). For architecture and benchmarks, see [`README.md`](README.md). For open design questions and resolved decisions, see [`QUESTIONS.md`](QUESTIONS.md).

---

## 1. Choose the Right Subcommand

| Goal | Command | Speed / Notes |
|---|---|---|
| **Fast edit-check** on an Android `mcj.toml` project (compile only) | `mcj build <dir> --no-dex` | Incremental Kotlin K2 + native Java; skips DEX/APK |
| **Build Android debug APK** (standalone, zero Gradle, zero `d8`) | `mcj build <dir> --apk ./app.apk` | Native C++ multi-DEX pre-dexing (cached globally) + native `apksigner` (~0.9 s hot repack) |
| **Build shrunk release APK** (R8 + custom or debug signing) | `mcj build <dir> --release --apk ./app-rel.apk` | Auto-compiles/runs R8 (falls back to JVM unless `--no-java-fallback`) |
| **Run Android unit / Robolectric / Compose UI tests** | `mcj test <dir> [--filter <pat>] [-Dkey=val]` | JUnit 4 + Robolectric; use `--filter` for sub-second iteration |
| **Run static Android lint checks** | `mcj lint <dir> [--strict] [--sdk-lint]` | ~50 ms native manifest/res/BuildConfig/security checks |
| **Verify `mcj.toml`, Maven deps, resources & `BuildConfig` only** | `mcj build <dir> --check` | Stops before compiling Kotlin/Java |
| **Convert `.class` / `.jar` / dirs to Android `.dex` (multi-DEX)** | `mcj dex <inputs...> -o <out.dex\|out_dir>` | Native C++ multi-DEX v035/v037 + `invokedynamic` desugaring; auto-splits at 65,000 refs |
| **Repack, version-stamp, 16 KB align & sign an existing APK** | `mcj repack <base.apk> -o <out.apk> [flags]` | Zero-recompression ZIP passthrough, binary AXML `versionCode`/`versionName` patching, `--replace`/`--replace-dir`, `--abi`, `zipalign -P 16 4`, native AOT `apksigner` (ideal for Flutter/RN/Expo APK packaging) |
| **Compile `.java` (native C++) or `.kt` (Kotlin K2) to `.class` (+ `.dex`)** | `mcj [-d out] [--dex out/classes.dex] <files...>` | ~20–45 ms zero-JVM native C++20 compiler for `.java`; routes `.kt` directly through Kotlin K2 |
| **AOT-compile Java / Kotlin / `.class` / `.jar` to native ELF / `.so`** | `mcj aot <inputs...> -o <bin> [aot flags]` | Pure Clang/LLVM IR (`.ll`) + `libmcj_rt.a`; Linux `x86_64` & Android `arm64` |
| **Drop-in `javac` replacement for existing scripts / Gradle** | `make jdk && source dist/mcj-jdk/env.sh` | Wraps installed JDK, routes `javac` to native `mcj` with safe fallback to `javac.real` |

---

## 2. Prerequisites & Auto-Detection

`mcj` auto-detects toolchains with zero environment variables required on properly provisioned Linux machines:

- **Building `mcj` itself:** C++20 compiler (`g++ >= 11` or `clang++ >= 14`), `cmake >= 3.16`, `zlib1g-dev`, `pthreads` (`make build` → `build/mcj`).
- **JDK (for Kotlin K2, `mcj test`, and JVM fallbacks):** `detect_java_home()` scans `$JAVA_HOME`, `/usr/lib/jvm`, SDK caches, and `PATH`, preferring **JDK 17–21** for Kotlin 2.0.21 compatibility.
  > **Pitfall — JDK 25+/27+ with Kotlin 2.0.21 or build-tools 34 `d8`:** Kotlin 2.0.21's compiler and Android build-tools 34 `d8` reject classfile major versions > 65 (JDK 21). If you explicitly override `JAVA_HOME` to JDK 25/27, `mcj build` (Kotlin K2) or `d8` on freshly compiled `.class` files can fail (`Unsupported class file major version 71`). Prefer leaving `JAVA_HOME` unset (letting `mcj` pick JDK 17–21) or passing `javac --release 17` when targeting `d8`.
- **Android SDK:** `detect_android_sdk()` checks `$ANDROID_HOME`, `$ANDROID_SDK_ROOT`, project `local.properties`, `~/Android/Sdk`, and `~/.cache/*sdk*`. Needs `platforms/android-<compile_sdk>/android.jar` and `build-tools/*` (`aapt2`, `zipalign`, `apksigner.jar`, `d8.jar`).
- **Clang/LLVM for `mcj aot`:** Auto-discovers `$MCJ_CLANG` → newest `/usr/lib/llvm-*/bin/clang` → `PATH` → **Android NDK's bundled Clang/lld** (works for host `x86_64` even when system `clang` is not installed!). For `--target android-arm64`, auto-detects the newest installed NDK under `<sdk>/ndk/` (e.g. NDK r27d LTS Clang 18, API 26).
- **On-demand OpenSSL 3.5.10 (zero flags):** If an AOT-compiled program references JCA/crypto APIs (`MessageDigest`, `Signature`, `KeyFactory`, `KeyStore`, `X509Certificate`, `javax.crypto.*`, `org.conscrypt.*`), `mcj aot` reuses system `/usr/include/openssl/evp.h` + `-lcrypto` on Linux host when present, and otherwise automatically downloads official `openssl-3.5.10.tar.gz` (SHA-256 verified) and compiles static `libcrypto.a` into `~/.cache/mcj/third_party/openssl-3.5.10/<target>/` (including cross-compiling for `--target android-arm64`). Non-crypto builds incur zero downloads and zero OpenSSL overhead.

---

## 3. Copy-Paste Recipes for Agents

### Android Project Edit-Compile-Test Loop (`mcj.toml`)
```bash
# Fast static checks + filtered unit test (ideal tight agent loop)
mcj lint .
mcj test . --filter MyFeatureTest

# Incremental debug APK (native C++ multi-DEX + native apksigner; ~0.9s hot repack)
mcj build . --apk ./app-debug.apk

# Strict zero-JVM verification of native SDK tools
mcj build . --no-java-fallback --apk ./app-debug.apk

# Clean project build (still hits global ~/.cache/mcj/lib-dex/ in ~105 ms!)
mcj build . --clean --apk ./app-debug.apk

# Release APK with R8 shrinking + single ABI + monotonic versionCode bump
mcj build . --release --abi arm64-v8a --bump-version --apk ./app-release.apk
```

### AOT-Compiling a JAR or Java/Kotlin Program
```bash
# Default: Linux x86_64 ELF, -O3, --gc=stw, method-level RTA tree-shaking ON
mcj aot app.jar -o ./app

# Short-lived throughput-heavy CLI tool (no-GC TLAB allocator, parallel Clang, stats)
mcj aot tool.jar --main com.example.CliMain --gc=none -j --stats -o ./tool

# Fast iteration compile (-O1 or -O0) with reflection/service roots preserved
mcj aot app.jar -O1 --keep 'com.example.plugins.*' --keep com.example.DynamicImpl -o ./app

# Cross-compile to Android ARM64 PIE executable or shared library (.so)
mcj aot MyApp.java --target android-arm64 -o ./myapp_arm64
mcj aot MyApp.java --target android-arm64 --shared -o ./libmyapp.so

# Inspect generated pure opaque-pointer LLVM IR
mcj aot MyApp.java --emit-llvm -o ./myapp.ll          # single merged .ll, skips Clang
mcj aot app.jar --keep-ir -o ./app                   # keeps app.mcj_ir/*.ll alongside binary
```

### Standalone Native Multi-DEX (`mcj dex`)
```bash
# Single DEX output (auto-switches to stem2.dex, stem3.dex if >65k refs)
mcj dex classes_dir/ lib.jar -o out/classes.dex --stats

# Explicit directory output (emits classes.dex, classes2.dex, ...)
mcj dex dep1.jar dep2.jar -o out_dex_dir/ --stats
```

### Standalone Fast APK Repacker (`mcj repack`)
```bash
# Replace Hermes bundle (React Native/Expo) or Flutter AOT libapp.so + flutter_assets,
# stamp AndroidManifest.xml versionCode/versionName, 16 KiB zipalign, and sign natively:
mcj repack base.apk -o out.apk \
  --replace assets/index.android.bundle=index.android.bundle:stored \
  --version-code 54 --version-name 1.0.54 --no-java-fallback

mcj repack base.apk -o out.apk \
  --replace lib/arm64-v8a/libapp.so=arm64-v8a/app.so:stored \
  --replace-dir assets/flutter_assets=flutter_assets \
  --abi arm64-v8a --version-code 42 --version-name 2.0.42 --no-java-fallback
```

### Drop-In JUnit 4 & Robolectric Acceleration (`mcj-nos` + `McjNosJunitWrapper`)

Stock JUnit 4 and Robolectric CLI runners (such as `org.junit.runner.JUnitCore`, `McjJUnitRunner`, or repo-specific Robolectric harnesses) parse flags once, execute, and exit. `runner/mcj-nos-junit-wrapper.jar` (`McjNosJunitWrapper`, zero compile-time dependencies, rebuildable with `make nos-junit-wrapper`) adds a cooperative `--wait-stdin` checkpoint/restore boundary so you warm the JVM + Robolectric `Sandbox` + `android-all-instrumented` once and restore across repeated test edits.

**1. Build `mcj-nos` (Linux `x86_64`) and checkpoint the immutable framework/dependency classpath:**
```bash
cmake --build build --target mcj-nos

# Keep mutable test/app compile output dirs OUT of the checkpoint classpath so
# edits never invalidate the image; pass them via --overlay on restore.
# Use --forbid-prefix to fail fast if warmup leaves a mutable path open.
env -i PATH=/usr/bin:/bin HOME="$PWD" ./build/mcj-nos checkpoint "$PWD/nos-junit.img" \
  --wait-stdin "$PWD/nos-junit.ready" \
  --key-file "$PWD/deps.key" \
  --forbid-prefix "$PWD/build/test-classes" \
  --timeout-ms 120000 -- \
  "$JAVA_HOME/bin/java" -Xmx1g \
  -XX:+UseParallelGC -XX:ParallelGCThreads=2 -XX:CICompilerCount=2 \
  -XX:-UsePerfData -XX:+DisableAttachMechanism \
  -cp "runner/mcj-nos-junit-wrapper.jar:$FRAMEWORK_AND_DEPS_CP" \
  McjNosJunitWrapper \
  --ready-file "$PWD/nos-junit.ready" \
  --ready-marker MCJ_NOS_READY \
  --preload-class org.junit.runner.JUnitCore \
  --warmup-junit com.example.EmptyRobolectricWarmupTest
```
- Use `--warmup-junit <fqcn>` (reflective `JUnitCore.runClasses`, avoids `System.exit`) or `--warmup-main <MainClass>` + `--warmup-arg <arg>` (for warmup mains that return normally) to warm Robolectric `Sandbox` + `android-all-instrumented` + instrumentation before checkpoint.
- Use `--preload-class <fqcn>` (loads without static `<clinit>`) or `--init-class <fqcn>` (loads + runs `<clinit>`) to pre-load additional immutable framework classes. Pass `--no-gc` to skip pre-checkpoint `System.gc()` compaction.

**2. Edit-compile-restore loop with `--overlay` (single-line, newline-delimited, or `@argfile`):**
```bash
# Recompile only your edited test/app classes into build/test-classes/, then restore:
printf '%s\n' \
  --main org.junit.runner.JUnitCore \
  --overlay "$PWD/build/test-classes" \
  --prop robolectric.offline=true \
  -- \
  com.example.MyRobolectricTest \
  | ./build/mcj-nos restore "$PWD/nos-junit.img" --key-file "$PWD/deps.key" --inherit-cwd

# Or pass a long classpath / args with spaces via an @argfile:
cat > /tmp/junit.req <<EOF
--main org.example.CustomRobolectricMain
--overlay "$PWD/build/app-classes"
--overlay "$PWD/build/test-classes"
--prop custom.flag=true
--
--filter "MyRobolectricTest#testSomething"
EOF
printf '@%s\n' /tmp/junit.req \
  | ./build/mcj-nos restore "$PWD/nos-junit.img" --key-file "$PWD/deps.key" --inherit-cwd
```

**ClassLoader identity & `TCCL` vs. 1-arg `Class.forName(name)`:**
- `--overlay <dir-or-jar>` (repeatable) builds an overlay-first `URLClassLoader` (`OverlayClassLoader`) that loads `.class` files and resources physically present in `--overlay` **child-first** (shadowing older versions even if they were on the checkpoint classpath) while delegating JDK and shared test-framework packages (`java.*`, `javax.*`, `jdk.*`, `sun.*`, `com.sun.*`, `org.junit.*`, `junit.*`, `org.hamcrest.*`, `org.robolectric.*`, `android.*`, `androidx.test.*`) **parent-first** so warmed `@Test`/`@RunWith` annotations and Robolectric `Sandbox` identities never split with `ClassCastException`. Customize per restore with repeatable `--parent-first-prefix <pfx>` and `--child-first-prefix <pfx>`.
- `McjNosJunitWrapper` sets `Thread.currentThread().setContextClassLoader(overlayLoader)`. Runners that load test classes via `TCCL` (such as `JUnitCore` and `McjJUnitRunner`) pick up `--overlay` classes automatically.
- If a stock runner on the base classpath resolves test classes using 1-arg `Class.forName(name)` (which uses the caller's defining `ClassLoader`, not `TCCL`), pass `--reload-main` on the restore request so `McjNosJunitWrapper` defines `<TargetMainClass>` (and `<TargetMainClass>$*`) in `OverlayClassLoader` while keeping framework packages parent-first. Keep mutable test/app modules out of the base checkpoint `-cp` (and pass the full edited module dir/JAR in `--overlay`) to avoid split-package access errors and stale-file exit `42` invalidations.

---

## 4. Accurate CLI Flags & Defaults

### `mcj build <project-dir>`
- `--debug` (default) / `--release` — select variant (`release` runs R8 minification if `minify = true` in `mcj.toml`)
- `--no-dex` / `--dex` (default: emit DEX) — skip or enable `classes.dex` emission
- `--apk <out.apk>` — assemble, 16 KB page-align (`zipalign -f -P 16 4`, fallback `-f -p 4`), and sign APK (`--v1-signing-enabled false` when `min_sdk >= 24`, implies `--dex`)
- `--abi <abis>` / `--abi=<abis>` — comma-separated ABI filter (e.g. `--abi arm64-v8a` or `--abi arm64-v8a,armeabi-v7a`); overrides `[packaging].abi_filters` in `mcj.toml`
- `--check` — resolve Maven deps, link resources (`R.jar`), and generate `BuildConfig.java`, then exit without compiling sources
- `--clean` — wipe project-local `app/build/mcj/` (preserves global `~/.cache/mcj/`, including `lib-dex/`!)
- `--clean-global-cache` — purge the entire global cache (`$MCJ_CACHE_DIR` / `~/.cache/mcj/`) before building
- `--no-java-fallback` — fail if native AOT SDK tool (`apksigner`/`d8`/`r8`) cannot run instead of falling back to JVM (sets `MCJ_NO_JAVA_FALLBACK=1`)
- `--bump-version`, `--version-code <N>`, `--version-name <S>` — version stamping
- `--offline` — disallow network fetches in Maven resolver
- `-q`, `--quiet` — suppress progress lines; `--stats` — print phase timings
- `-o`, `-d <dir>` — override build output directory

### `mcj test <project-dir>`
- `--filter <pattern>` — filter JUnit test class/method substring
- `--compile-only` — compile main + test sources without executing JUnit
- `--clean`, `--offline`, `-q`/`--quiet`, `--stats`
- `-Dkey=value` (repeatable) — forward JVM system properties to test runner (e.g. `-Dmemories.recordScreenshots=true`)

### `mcj lint <project-dir>`
- `--strict` — treat warnings as non-zero exit errors
- `--sdk-lint` — additionally invoke Android SDK `lint` if installed

### `mcj dex <input.class|dir|jar ...>`
- `-o`, `--output <classes.dex|out_dir>` (default: `classes.dex`) — writes `classes.dex`, `classes2.dex`, ... when target is a directory (or trailing `/`, or non-`.dex` path with >1 shard), or `stem.dex`, `stem2.dex`, ... when target ends in `.dex` and splits into >1 shard. Automatically skips `module-info.class` and `META-INF/versions/*`.
- `--stats` — print class count, shard count, byte size, and elapsed time

### `mcj aot <input.java|.kt|.class|.jar|dir ...>`
- `-o`, `--output <path>` — output path (default: `a.out`, `libmcj_app.so` with `--shared`, or `a.out.ll` with `--emit-llvm`)
- `-O0` | `-O1` | `-O2` | `-O3` — LLVM optimization level (**default: `-O3`**; use `-O1` or `-O0` for faster one-off compiles of huge JARs)
- `--gc <stw|none>` / `--gc=<stw|none>` — **default: `stw`** (arena-backed multi-threaded stop-the-world conservative mark-sweep, 100 MiB default primary arena; AOT binaries accept runtime flags `--mcj-gc-arena=<size>` / `--mcj-gc-arena <size>` in `64K..64G`, `--mcj-gc-trim`, and `--mcj-gc-max-heap=<size>`, stripped before Java `main`, stopping at `--`; `mcj build --release` passes `--mcj-gc-arena=4G` to native `r8` while keeping `100M` for `d8`/`apksigner`); `none` selects lock-free TLAB bump-pointer block allocator (reclaims at process exit)
- `--target <host|android-arm64>` — **default: `host`** (native Linux `x86_64`); `android-arm64` cross-compiles via Android NDK
- `--shared` — emit `.so` shared library exporting `mcj_aot_main` (implies `--all-classes`)
- `--main <class>` — explicit entry point (`com.foo.Main` or `com/foo/Main`; overrides `MANIFEST.MF` `Main-Class`)
- `--keep <class|glob>` (repeatable) — keep classes/packages matching exact name, `pkg.*`, or `pkg.**` during RTA tree-shaking
- `--all-classes` — disable reachability tree-shaking completely
- `--shake-methods` (**default: ON**) / `--no-shake-methods` — toggle method-level RTA pruning (disabling keeps all methods of reachable classes)
- `--no-resources` — skip embedding non-`.class` JAR resources (default: embed)
- `--release-version <N>` (alias `--java-version <N>`, **default: `25`**) — Multi-Release JAR target version
- `-j[N]`, `--jobs[=N]` — parallel Clang compilation workers (`0` or bare `-j` = all CPU cores; default `0`)
- `--max-classes-per-tu <N>` (**default: `24`**), `--max-loc-per-tu <N>` (**default: `3000`**; `0` = class-count only) — LLVM IR TU sharding knobs
- `--no-obj-cache` — bypass incremental per-TU `.o` cache (`~/.cache/mcj/aot-obj-llvm/`)
- `--emit-llvm`, `--emit-ir` — write single merged opaque-pointer `.ll` file without running Clang
- `--keep-ir` — preserve intermediate `.ll` files in `<out>.mcj_ir/` (and `<out>.ll` for single-TU builds)
- `-cp`, `-classpath`, `--class-path <cp>` — extra classpath JARs/dirs (also used when compiling `.java`/`.kt` inputs)
- `--android`, `--no-android` (**default in `mcj aot`: `--no-android`**; **default in direct `mcj`: `--android`**), `--android-sdk <path>`, `--api <level>`
- `--verbose`, `-v`, `--stats`, `@argfile`

### Direct `mcj [options] <source.java|source.kt ...>`
- `-d <dir>` (default `.`), `-cp`/`-classpath <cp>`, `--android-sdk <path>`, `--api <level>`, `--no-android`, `--no-java-fallback` (fail if `.kt` inputs require Kotlin K2; pure `.java` compiles 100% natively in C++), `--dex <out.dex>`, `--dex-only <out.dex>`, `--native <out>` (accepts all AOT flags above), `--stats`, `@argfile`, `-v`/`--version`.
- **Java vs. Kotlin routing:** `.java` files compile 100% natively in C++20 (`src/java/`, ~20–45 ms zero JVM). All `.kt` inputs route directly through Kotlin K2 (`McjKotlinRunner`, accelerated via `mcj-nos` Linux x86_64 checkpoint/restore) with paired `.java` files compiled natively against K2 output.

---

## 5. Environment Variables

| Variable | Effect |
|---|---|
| `MCJ_CACHE_DIR` | Override global cache root (default: `~/.cache/mcj`, fallback `/tmp/mcj-cache`). **Use a scratch dir in tests/CI** if testing `--clean-global-cache` or isolated caches. |
| `MCJ_NOS` | `0`: disable Linux `x86_64` `mcj-nos` stock-JDK Kotlin K2 checkpoint/restore zygote and always use plain one-shot `java` (default: enabled automatically when `mcj-nos` sits beside `mcj`). |
| `MCJ_NOS_PROJECT` | Controls project-scoped `mcj-nos` zygotes (`<cache>/nos-proj/<hash>/`, pre-warmed on a scratch copy of the project's sources + classpath/plugins for **~1.0 s** 1-file incremental edits on 46k-LOC `memories`, zero background daemons): **ON by default** for non-`cli:` Android/project builds (`0` forces lightweight generic `nos/`, `1` forces `nos-proj/` even for standalone `cli:` invocations). |
| `MCJ_NOS_MAX_IMAGES` | Max number of valid `mcj-nos` zygote images retained per directory (`nos/` and `nos-proj/`) during auto-pruning on warmup (default: **`4`**; `0` disables LRU eviction while still pruning stale `nos_sig` / `boot_id` / corrupt / orphaned images; skips locked active restores). |
| `MCJ_K2_BACKEND_THREADS` | **Opt-in** non-negative integer forwarded as `-Xbackend-threads=<N>` to Kotlin K2 JVM backend codegen (default: **`1`** — flag omitted). **Warning: do NOT enable `0` by default on Kotlin 2.0.x**; upstream Kotlin 2.0.21's experimental multi-threaded backend has a metadata race (`@kotlin.Metadata.d1` `JvmPropertySignature.field`) under high thread counts. |
| `MCJ_NATIVE_TOOLS` | `0`: force JVM for SDK tools (`apksigner`/`d8`/`r8`). `1`: ignore cached `.fail` markers and retry native AOT compile/run. Unset: auto-compile & run natively with automatic `.fail` fallback to JVM. |
| `MCJ_NO_JAVA_FALLBACK` | `1`: fail instead of falling back to JVM when a native SDK tool fails or when `.kt` inputs require the Kotlin K2 runner (equivalent to `--no-java-fallback`). |
| `MCJ_NATIVE_TOOLS_DIR` | Override directory for auto-compiled SDK tools & `.fail` sidecars (default: `<cache>/native-tools`). |
| `MCJ_UNCOMPRESSED_DEX` | `1`: store DEX uncompressed (`zip -0`) in debug/release APKs instead of default DEFLATE (`zip -6`). |
| `MCJ_RELEASE_STORE_FILE`, `MCJ_RELEASE_STORE_PASSWORD`, `MCJ_RELEASE_KEY_ALIAS`, `MCJ_RELEASE_KEY_PASSWORD` | Custom release APK keystore credentials (resolved from shell env or project `.env`; falls back to debug keystore if unset). |
| `MCJ_GC_THRESHOLD_MB` | Runtime knob for `--gc=stw` AOT binaries: initial heap threshold (in MB) before triggering stop-the-world GC (or pass `--mcj-gc-arena=<size>` on the AOT binary's command line, e.g. `--mcj-gc-arena=2G`, range `64K..64G`, default `100M`). |
| `MCJ_GC_STATS` | Runtime knob for `--gc=stw` AOT binaries: set `1` to print STW GC summary stats (`cycles`, `forced`, `aborts`, `pause_ms`/`stw`/`mark`/`sweep`, `dtor_ms`, `alloc_MB`/`live_MB`, `arenas`) to stderr on process exit. |
| `MCJ_ENABLE_ASSERTIONS` | Runtime knob for AOT binaries: set `1` to enable Java `assert` checks (`desiredAssertionStatus() == true`; default `0` matches JVM `-da`). |
| `MCJ_CLANG` | Explicit path to `clang` or `clang++` for `mcj aot`. |
| `MCJ_RUNTIME_DIR` | Explicit path to `src/native/runtime/` for `mcj aot` (auto-detected relative to the `mcj` binary). |
| `MCJ_STRICT`, `MCJ_VERBOSE`, `MCJ_BYPASS`, `MCJ_AUTO_ANDROID` | `mcj-jdk/bin/javac` drop-in shim controls (`1` = fail instead of `javac.real` fallback / log timing / bypass to `javac.real` / auto-inject `android.jar`). |

---

## 6. Cache Layout (`~/.cache/mcj/` or `$MCJ_CACHE_DIR`)

| Path | Contents | When to Clean |
|---|---|---|
| `maven/` | Downloaded Maven `.pom`, `.module`, `.jar`, `.aar` files | Rarely (corrupt download only) |
| `aar-unpacked/`, `aar-jars/`, `aar-flat/` | Extracted AAR resources/JARs and `aapt2` `.flat` archives | Rarely (content-hashed) |
| `lib-dex/` | Global content-addressed pre-dexed library multi-DEX shards (`mcj-dex-v4-<hash>/` or `d8-v3-<hash>/`), hardlinked into `app/build/mcj/<variant>/lib-dex/` | Survives `mcj build --clean`; purged only by `--clean-global-cache` or `rm -rf` |
| `native-tools/` | Auto-compiled native `apksigner`/`d8`/`r8` ELFs and `<tool>-<hash>.fail` fallback markers | Delete `.fail` (or pass `MCJ_NATIVE_TOOLS=1`) after upgrading `mcj` to retry a previously failed tool |
| `aot-rt/` | Cached `libmcj_rt_llvm_*.a` static runtimes & target layout probes (`layout_*.ll`) | Auto-invalidated by runtime header/source content hash |
| `aot-obj-llvm/` | 128-bit content-addressed per-TU `.o` cache for `mcj aot` | Bypass with `--no-obj-cache`; safe to `rm -rf` anytime to reclaim disk |
| `third_party/` | On-demand fetched & compiled static C/C++ libs (e.g. `openssl-3.5.10/<target>/lib/libcrypto.a`) | Safe to keep permanently; auto-rebuilt if deleted |
| `idx-*.mcjidx` | Parallel classpath binary indexes | Auto-invalidated by JAR/dir mtime+size |
| `cp-snaps/` | Global content-addressed K2 classpath snapshots (`<sha1>.snap`) for immutable external JARs (Maven/Gradle/`android.jar`); mutable dirs (`java-classes`) and project-local JARs (`R.jar`) stay project-local | Survives `mcj build --clean`; purged only by `--clean-global-cache` or `rm -rf` |
| `nos/`, `nos-proj/` | Private (`0700`/`0600`) Linux `x86_64` `mcj-nos` stock-JDK Kotlin K2 v3 zygote images (heap-compacted `ParallelGC 10/20`, eager 4-worker `pread64` restore, `ST_NOEXEC` fail-closed; `<hash>/`, `<hash>.key`, `<hash>.fail`; `nos-proj/` default for Android/project builds, keyed strictly on external immutable deps so `--clean` and `R.jar`/`BuildConfig` regen reuse it with 0 rewarm; `nos/` for standalone `cli:` or `MCJ_NOS_PROJECT=0`) built with scrubbed env (zero user secrets); auto-invalidated across reboots or JDK/external-JAR updates (exit `42` triggers automatic single re-warm) and auto-pruned on warmup (stale `nos_sig`/`boot_id` + LRU cap `MCJ_NOS_MAX_IMAGES=4`, skipping locked restores) | Safe to `rm -rf` anytime to reclaim disk or force fresh warm-up; delete `.fail` (or rebuild `mcj-nos`) to retry after failure |
| `k2-runner-*`, `cli-k2/`, `junit-runner/`, `debug.keystore` | Kotlin K2 incremental caches, JUnit runner JAR, auto-generated debug keystore | Safe to delete if K2 incremental state ever gets wedged |

**Rule of thumb:** Use `mcj build <dir> --clean` for normal clean rebuilds (fast — keeps `lib-dex/`, `maven/`, `native-tools/`, and `aot-rt/` warm!). Reserve `--clean-global-cache` for debugging cache corruption or testing true cold-machine behavior (preferably with `MCJ_CACHE_DIR=/tmp/scratch`).

---

## 7. Agent Guardrails & Troubleshooting

### Choosing Pure AOT vs. `mcj-nos` (Recommended Defaults)
1. **Default — Pure AOT (`mcj aot`, zero daemons, zero checkpoints):** For most OSS projects, personal machines, and CI/containers, ship stateless `--oneshot` native binaries (`javac`, `turbine`, `d8`, `apksigner`, `manifest-merger`, and `--seal-plugins` for `ErrorProne`/`NullAway` or fixed annotation processors). This captures ~80–93% of peak speedup with `3–10×` less CPU/RAM, no background processes, and no checkpoint fragility.
2. **Optional local turbo — `mcj-nos pool --exec` (still zero checkpoints):** Host the same AOT binaries behind `mcj-nos pool --exec` for sub-100 ms in-RAM JAR/AST caching on developer boxes. Pass `--mcj-gc-trim` and `--mcj-gc-max-heap=<size>` on long-lived workers (like `turbine`) to return empty STW slabs to the OS between jobs.
3. **Crash recovery:** Retry unexpected stateless AOT crashes/signals (not ordinary non-zero compile errors) transparently on stock JDK. Under `--exec` pools, rely on ~20–50 ms worker respawn and fall back to stock JDK if the same input crashes repeatedly.
4. **Reserve `mcj-nos` checkpoint/restore for unsealed JVM tools:** Use Linux `x86_64` `checkpoint`/`restore` only as an escape hatch for tools that cannot easily be AOT-sealed — `kotlinc` (KSP/KAPT/Compose), dynamic Maven/Gradle annotation processors (Lombok, MapStruct, Hilt), or arbitrary off-the-shelf JVM CLIs/test runners.
5. **Keep build targets fine-grained:** Avoid horizontally bundling many unrelated packages into giant single-threaded mega-targets (hurts clean parallelism and triggers non-incremental `turbine` cliffs). Fine-grained targets + fast AOT + low wrapper/ZIP overhead win.

### Core `mcj aot` Design Boundaries
1. **Short-lived CLI / build-tool target:** `mcj aot` optimizes for millisecond startup and high short-lived throughput — not long-running servers. Pick `--gc=none` for short-lived CLI batch tools (2–5× faster allocation, zero GC pauses, OS reclaims memory on exit) and keep default `--gc=stw` when heap churn exceeds available RAM.
2. **Strictly sealed (closed) world:** All classes must be known at AOT compile time. If RTA-reachable bytecode invokes `ClassLoader.defineClass`, `SecureClassLoader.defineClass`, `URLClassLoader.defineClass`, `MethodHandles.Lookup.defineClass`/`defineHiddenClass`, `Unsafe.defineClass`/`defineAnonymousClass`, or `java.lang.reflect.Proxy.newProxyInstance`/`getProxyClass`, **`mcj aot` refuses to compile** with a clear `caller -> callee` error.
3. **Compile-time JVMS §4.10 Pass 3 verification:** `mcj aot` always verifies bytecode at compile time (0 runtime overhead; `StackMapTable` on v51+, Kildall inference on v≤49). Malformed bytecode fails immediately with `VerifyError: <cls>.<method><desc> @ pc=<N>: <reason>`.
4. **OpenJDK semantics:** On any observable ART vs. OpenJDK discrepancy, `mcj aot` follows modern OpenJDK (17–25).
5. **Avoid concurrent builds in the same project directory:** Global caches (`lib-dex/`, `aot-obj-llvm/`, `aot-rt/`, `third_party/`) use atomic temp-file/dir renames, but `app/build/mcj/` inside a single project directory is NOT lock-guarded for simultaneous writers. Run one `mcj build` / `mcj test` per project directory at a time.

### Symptom → Fix Table

| Symptom | Likely Cause | Fix |
|---|---|---|
| `mcj aot: closed-world AOT compilation refused: ...` | Reachable code calls `defineClass` or `Proxy.newProxyInstance` | Remove/replace dynamic class generation or dynamic proxy, or ensure the call is dead so RTA prunes it |
| `mcj aot: VerifyError: ... @ pc=...` | Malformed input `.class` or invalid `StackMapTable` | Recompile input bytecode with a valid compiler (`javac` / `kotlinc` / `mcj`) |
| `ClassNotFoundException` or `NoSuchMethodError` in AOT binary for a class that IS in the JAR | Reflective lookup (`Class.forName` with non-literal name or `ServiceLoader`) or JNI C callback into a `-cp` dependency pruned by RTA | Pass `--keep 'com.pkg.**'` (or `--no-shake-methods` / `--all-classes`); primary input JNI callbacks are retained automatically |
| `UnsatisfiedLinkError` in AOT binary calling a `native` method | Shared library not loaded or not found via `java.library.path` / `LD_LIBRARY_PATH` / exe dir | Call `System.load("/abs/path/libfoo.so")` or `System.loadLibrary("foo")` with `LD_LIBRARY_PATH` set (see `tests/aot_jni/README.md`; JNI `DefineClass` is refused per closed-world policy) |
| `NoSuchMethodError` for a `java.*` / `javax.*` JDK method in AOT binary | Unmodeled JDK stdlib API in `libmcj_rt.a` | Check `src/native/runtime/mcj_rt_builtins.def` or file an FR; for SDK tools, omit `--no-java-fallback` to allow JVM fallback |
| `Unsupported class file major version 71` in `d8` or Kotlin K2 failure | `JAVA_HOME` points to JDK 25/27 instead of JDK 17–21 | Unset `JAVA_HOME` (let `mcj` auto-detect JDK 17–21) or compile `.class` inputs with `javac --release 17` |
| Native SDK tool keeps falling back to JVM even after upgrading `mcj` | Cached `<tool>-<hash>.fail` sidecar in `<cache>/native-tools/` | Run once with `MCJ_NATIVE_TOOLS=1` (or delete the `.fail` file) |
| `clang/clang++ not found` in `mcj aot` | Neither system Clang nor Android NDK is installed | Install `clang` or Android NDK (NDK's bundled Clang works for host too), or set `MCJ_CLANG=/path/to/clang` |
| Missing transitive class in `mcj build` / `mcj test` after editing `mcj.toml` | Stale `deps.lock` or `test-deps.lock` | Run `mcj build <dir> --clean` (or delete `app/build/mcj/<variant>/deps.lock`) |
