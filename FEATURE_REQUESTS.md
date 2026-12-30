# Feature Requests for `mcj`

---

## FR-8 (P0): Native AOT `d8` / `r8` Execution (SDK-Tool Phase B in `libmcj_rt.a`)

**Current gap:** `mcj aot` (LLVM IR backend) cleanly AOT-compiles Android SDK's `apksigner.jar`, `d8.jar` (`D8`, 6,645 classes), and `d8.jar` (`R8`, 7,162 classes) into local native ELFs (e.g. `memories/.mcj-tools/{apksigner,d8,r8}`). Native `apksigner` now runs 100% natively (signing & verifying `memories.apk` with `--no-java-fallback` in ~770 ms), **but native `d8` and `r8` still fail at startup and fall back to JVM `d8.jar`** (~51 s on clean `memories` builds).

**First observed failure in `.mcj-tools/d8`:**
```text
Exception in thread "main" java.lang.NoSuchMethodError: java/math/RoundingMode.values()[Ljava/math/RoundingMode;
    at com.android.tools.r8.internal.vh1.<clinit>(...)
    at com.android.tools.r8.D8Command.parse(...)
    at com.android.tools.r8.D8.main(...)
```
(`java/math/RoundingMode` constants `UP`..`UNNECESSARY` are registered in `src/native/runtime/mcj_rt_builtins.def`, but `values()` / `valueOf(String)` are missing.)

**Requested behavior:**
- Implement `java/math/RoundingMode.values()` / `valueOf(String)` and close any subsequent Phase B JDK runtime gaps encountered by `D8` and `R8` (e.g. `ForkJoinPool`, `ZipFile`, `FileChannel`, etc.) until both:
  1. `d8 --min-api 26 --output <dir> <classes/jars...>` runs end-to-end natively with `--no-java-fallback` and passes `dexdump -f`.
  2. `r8 --release --min-api 26 ...` shrinks and dexes `memories` end-to-end natively with `--no-java-fallback`.

---

## FR-16 (P0): Enable Multi-Threaded Kotlin K2 JVM Backend (`-Xbackend-threads=0`)

**Current gap:** On a clean `memories` Debug APK build (`41.2 s` total with `mcj-nos`), everything outside K2 (`cp + res + java + dex + lib-dex + apk`) takes only **3.8 s (9%)**, while Kotlin K2 + Compose compilation of 53 `.kt` files (46k LOC → 1,703 classes) takes **37.4 s (91%)**. `runner/McjKotlinRunner.java` does not pass `-Xbackend-threads=0` to `service.compileJvm(...)`, so Kotlin 2.0.21 defaults to **1 thread** for JVM IR lowering and bytecode generation, leaving 15 of 16 CPU cores idle during backend codegen.

**Requested behavior:**
- Pass `-Xbackend-threads=0` (or configurable via env e.g. `MCJ_K2_BACKEND_THREADS`) in `runner/McjKotlinRunner.java` (and rebuild `runner/mcj-kotlin-runner.jar`) so K2 parallelizes JVM IR-to-bytecode codegen across available cores.
- Verify no Compose/Serialization plugin concurrency regressions (all 1,703 classes of `memories` compile deterministically, `dexdump -f` passes, and `mcj test` passes).

---

## FR-17 (P0): Global Content-Addressed K2 Classpath Snapshot Cache (`~/.cache/mcj/cp-snaps/`)

**Current gap:** `runner/McjKotlinRunner.java` stores per-JAR K2 classpath snapshots (`*.snap`) inside the project's `buildDir` (`app/build/mcj/<variant>/cp-snaps/`). Every `mcj build --clean` / `make apk-clean` wipes `cp-snaps/`, forcing K2 to re-run `service.calculateClasspathSnapshot(...)` over all 158 immutable Maven/AndroidX JARs (~40,000+ classes) from scratch — the exact problem FR-10 solved for `lib-dex/`.

**Requested behavior:**
- Cache immutable JAR classpath snapshots globally under `<mcj-cache-dir>/cp-snaps/` (keyed by canonical JAR path + size + mtime or content hash, matching `lib-dex/`), while keeping mutable directory entries (e.g. `java-classes`, `R.jar`) project-local or content-hashed.
- Clear `<mcj-cache-dir>/cp-snaps/` only when `--clean-global-cache` is passed (not on normal `--clean`).
- Benchmark `make apk-clean` on `memories` before/after to verify clean K2 build speedup.

---

## FR-18 (P1): Demand-Paged `mmap(MAP_PRIVATE)` Restore & Pre-Checkpoint Heap Compaction in `mcj-nos`

**Current gap:** Profiling `memories` with `mcj-nos` shows pure restore+exit of the Compose+Serialization zygote image takes **362.7 ms** (out of `3,510 ms` for a 1-file edit), scaling linearly with image size (`597 MiB` plain K2 → `213 ms`, `1,122.5 MiB` `memories` K2 → `363 ms`):
- `src/nos/blob.cpp` (`load()`) eagerly reads the entire `pages.bin` into anonymous mappings via `SYS_pread64` before resuming Java (~3.1 GB/s copy of 1.12 GiB).
- `McjKotlinRunner --nos-warmup` runs up to 12 warmup compiles under `-Xmx2g -XX:+UseParallelGC`, which does not aggressively shrink/uncommit dead old-gen pages on `System.gc()`, inflating `pages.bin` to **1.12 GiB**.

**Requested behavior:**
- Replace eager `SYS_pread64` page copying in `src/nos/blob.cpp` with page-aligned `SYS_mmap(..., MAP_PRIVATE | MAP_FIXED, pages_fd, run.offset)` demand paging (falling back to `pread64` only for sub-page/non-aligned runs if any) so untouched heap/metaspace pages are never faulted or copied on restore.
- Compact/shrink the JVM heap before checkpointing (e.g., `-XX:MinHeapFreeRatio` / `-XX:MaxHeapFreeRatio` or G1/Serial uncommit tuning during warmup) to shrink `pages.bin` well below 1.12 GiB.
- Target pure restore latency of **< 50 ms** (down from 363 ms) while keeping `tests/nos/run.sh` 100% green.

---

## FR-19 (P1): Project-Scoped `mcj-nos` Zygote with Pre-Warmed Classpath & In-Memory IC Caches

**Current gap:** Even after subtracting the `363 ms` restore cost, a warm `mcj-nos` 1-file `.kt` edit on `memories` still spends **~3,147 ms** inside `McjKotlinRunner.runCompile()` (down from `5,560 ms` cold — a 1.58× speedup vs. 3.3×–4.7× on small `.kt` files). Because the current zygote warms up only on a tiny synthetic `NosWarmup.kt` with an empty classpath and `keepIncrementalCompilationCachesInMemory(false)`, K2 still rebuilds its `KotlinCoreEnvironment` across all 158 JARs, loads `shrunk-classpath-snapshot.bin` and disk IC caches, and initializes Compose/Serialization plugin structures from scratch on every edit.

**Requested behavior:**
- Support an optional per-project `mcj-nos` zygote image (keyed on project classpath/plugins + toolchain) checkpointed *after* warming on the project's classpath/plugins (and optionally with `keepIncrementalCompilationCachesInMemory(true)` or pre-indexed JAR/VFS state) so 1-file incremental edits skip re-reading the 158-JAR classpath environment while still keeping **zero persistent background daemons**.
- Target pushing `memories` 1-file `.kt` edit (`--no-dex`) from **3.51 s → ~1.0–1.5 s** (and 1-file edit → signed APK from **4.41 s → ~2.0–2.5 s**).
