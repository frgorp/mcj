# mcj (my crappy javac)

An ultra-fast native Android-targeted Java compiler that emits both JVM `.class` files and Android `.dex` (`classes.dex`) directly — skipping both `javac` and `d8`.

## Quick Start

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
./tests/run_tests.sh
```

## Usage

```bash
# Compile Java -> .class AND direct Android classes.dex
./build/mcj --stats -d out --dex out/classes.dex MyActivity.java

# Emit DEX only (skip writing .class files)
./build/mcj --dex-only classes.dex MyActivity.java

# Standalone native .class/.jar -> .dex (fast d8 replacement)
./build/mcj dex out/ -o classes.dex
```

## Benchmark (v0.1)

Compiling 11 real Android Java files (5,702 LOC -> 53 classes -> verified `classes.dex`):

| Toolchain | Compile `.class` | Emit `.dex` | Total |
|---|---:|---:|---:|
| `javac` (17) + `d8` | 1,297 ms | 1,496 ms | **2,793 ms** |
| **`mcj`** (warm `.mcjidx` cache) | 33.9 ms | 10.9 ms | **44.8 ms (62x faster)** |

See [AGENTS.md](AGENTS.md) for architecture details, target repositories, and the roadmap (including Kotlin support for `memories` and `classicmaclauncher`).
