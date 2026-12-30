# mcj (my crappy javac)

An ultra-fast native C++20 Android-targeted Java & Kotlin compiler that emits JVM `.class` files, Android `.dex` (`classes.dex`), and **ahead-of-time (AOT) native machine code** (Linux `x86_64` & Android `arm64` ELF / `.so`) — bypassing Gradle, `javac`, and `d8`.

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
./build/mcj build /path/to/memories --apk /path/to/memories.apk               # standalone fresh debug APK
./build/mcj build /path/to/memories --release --apk /path/to/memories-rel.apk # R8-minified release APK
./build/mcj build /path/to/memories --bump-version --apk ./memories.apk       # monotonic versionCode stamp

# Run JUnit 4, Robolectric 4.x, Jetpack Compose UI & Roborazzi tests (zero Gradle!)
./build/mcj test /path/to/memories                                            # full suite (245/245 in 17.6s!)
./build/mcj test /path/to/memories --filter ModelContractTest                 # filtered test run (249 ms)
./build/mcj test /path/to/memories --filter ReadmeScreenshotTest -Dmemories.recordScreenshots=true

# Fast native static Android lint checks
./build/mcj lint /path/to/memories

# Compile Java or plain Kotlin -> .class AND direct Android classes.dex natively in C++
./build/mcj --stats -d out --dex out/classes.dex MyActivity.java

# Standalone native multi-threaded .class/.jar -> .dex (fast d8 replacement)
./build/mcj dex out/ -o classes.dex

# Ahead-of-time (AOT) compile Java, Kotlin, .class, or .jar -> native machine code (like ART dex2oat!)
./build/mcj aot MyApp.java -o ./myapp                              # standalone Linux x86_64 ELF (~29 KB)
./build/mcj aot MyApp.kt -o ./myktapp                              # standalone Kotlin -> native ELF
./build/mcj aot app.jar -o ./myapp                                 # bytecode .class/.jar -> native ELF
./build/mcj aot MyApp.java --target android-arm64 -o ./myapp_arm64 # Android ARM64 PIE executable (NDK)
./build/mcj aot MyApp.java --target android-arm64 --shared -o ./libmyapp.so  # Android ARM64 .so
./build/mcj --no-android --native ./myapp MyApp.java               # single-command native build
```

## Benchmarks (v0.3)

### Pure Android Java (11 files, 5,702 LOC -> 53 classes -> verified `classes.dex`)

| Toolchain | Compile `.class` | Emit `.dex` | Total |
|---|---:|---:|---:|
| `javac` (17) + `d8` | 1,297 ms | 1,496 ms | **2,793 ms** |
| **`mcj`** (warm `.mcjidx` cache) | 33.9 ms | 10.9 ms | **44.8 ms (62× faster)** |

### AOT Native Compilation (`mcj aot -O3` vs OpenJDK JVM)

| Workload | OpenJDK JVM | `mcj aot` Native ELF | Speedup / Size |
|---|---:|---:|---:|
| Cold startup (`CoreTest`, 20-run avg) | 33.32 ms | **2.18 ms** | **15.3× faster** (29 KB ELF) |
| Compute (`fib(40)` + 200M-iter loop) | 590 ms (0.62s wall) | **387 ms** (0.39s wall) | **1.52× faster** (zero JVM) |

### `memories` (46k LOC Kotlin + Jetpack Compose + `kotlinx.serialization` -> 1,703 classes -> 3.0 MB `classes.dex`)

| Mode | Wall Time |
|---|---:|
| No-op check (`UP-TO-DATE`) | **4.1 ms** |
| Hot 1-file incremental edit (`--no-dex`) | **1.05 s** |
| Hot 1-file incremental edit (+ full 1,703-class `classes.dex`) | **1.96 s** (native DEX: **464 ms**) |
| Hot 1-file incremental edit -> signed `./memories.apk` (`--apk`) | **2.62 s** (vs Gradle 2m 01s — **46× faster**) |

See [AGENTS.md](AGENTS.md) for architecture details and [MIGRATE_FROM_GRADLE.md](MIGRATE_FROM_GRADLE.md) for migrating existing Gradle Android projects to `mcj.toml`.
