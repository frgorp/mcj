# mcj (my crappy javac)

An ultra-fast native C++20 Android-targeted Java & Kotlin compiler that emits both JVM `.class` files and Android `.dex` (`classes.dex`) directly — bypassing Gradle, `javac`, and `d8`.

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
# Build an Android Kotlin+Compose / Java project (e.g. memories, classicmaclauncher)
./build/mcj daemon start
./build/mcj build /path/to/memories --no-dex   # ~1.1s hot incremental edit-check
./build/mcj build /path/to/memories            # ~1.8s hot incremental + classes.dex

# Compile Java -> .class AND direct Android classes.dex natively in C++
./build/mcj --stats -d out --dex out/classes.dex MyActivity.java

# Standalone native multi-threaded .class/.jar -> .dex (fast d8 replacement)
./build/mcj dex out/ -o classes.dex
```

## Benchmarks (v0.2)

### Pure Android Java (11 files, 5,702 LOC -> 53 classes -> verified `classes.dex`)

| Toolchain | Compile `.class` | Emit `.dex` | Total |
|---|---:|---:|---:|
| `javac` (17) + `d8` | 1,297 ms | 1,496 ms | **2,793 ms** |
| **`mcj`** (warm `.mcjidx` cache) | 33.9 ms | 10.9 ms | **44.8 ms (62× faster)** |

### `memories` (46k LOC Kotlin + Jetpack Compose + `kotlinx.serialization` -> 1,702 classes -> 3.02 MB `classes.dex`)

| Mode | Wall Time |
|---|---:|
| No-op check (`UP-TO-DATE`) | **7.8 ms** |
| Hot 1-file incremental edit (`--no-dex`) | **1.13 s** |
| Hot 1-file incremental edit (+ full 1,702-class `classes.dex`) | **1.78 s** (native DEX: **310 ms**) |

See [AGENTS.md](AGENTS.md) for architecture details, target repositories, and the next-phase roadmap (annotations in DEX, APK repack, standalone `aapt2`).
