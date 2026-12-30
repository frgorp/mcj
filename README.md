# mcj (my crappy javac)

An ultra-fast native C++20 Android-targeted Java & Kotlin compiler that emits both JVM `.class` files and Android `.dex` (`classes.dex`) directly — bypassing Gradle, `javac`, and `d8`.

## Quick Start

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
./tests/run_tests.sh
```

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
