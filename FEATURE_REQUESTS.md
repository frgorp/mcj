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

## FR-20 (P1): Stabilize `MCJ_NOS_PROJECT=1` Zygote Cache Key Across `--clean` (Unlock ~12 s Clean K2 / ~15.5 s Clean APK)

**Current gap:** Once a `MCJ_NOS_PROJECT=1` project zygote is warm, a **full 53-file / 46k-LOC clean Kotlin + Jetpack Compose compile of `memories` takes only `11.98–12.65 s`** (vs. `32.6 s` on the global zygote — **2.6× faster**, which would cut a full `make apk-clean` from `36.3 s` down to **`~15.5 s`**). However, `make apk-clean` (or any rebuild that recompiles `BuildConfig.java` or regenerates `R.jar`) currently triggers a **48–50 s project-zygote rewarm** every time, because:
1. `src/kotlin/kotlin_runner.cpp` (`nos-proj` key, lines 687–691) hashes *every* entry in `req.classpath` using `file_stat_sig()` / `dir_classes_sig()` (which includes mtime/inode), including mutable generated outputs inside `req.build_dir` (`app/build/mcj/<variant>/res-build/R.jar` and `app/build/mcj/<variant>/java-classes/`).
2. If the warmup JVM retains an open file descriptor / `ZipFile` mapping to `build_dir`'s `R.jar` at checkpoint time, `mcj-nos` itself will also reject the image (exit 42) after `--clean` recreates `R.jar` with a new inode/mtime.

**Requested behavior:**
- Keep `nos-proj` cache keys stable across `--clean` and `BuildConfig.java` / `R.jar` regeneration when external dependencies and compiler plugins haven't changed:
  - In `src/kotlin/kotlin_runner.cpp`, exclude mutable `build_dir` classpath entries (or hash them by content only when needed, and stage temporary copies of `build_dir` JARs/classes inside the scratch warmup dir before deleting scratch prior to checkpoint so the checkpointed JVM holds **zero** open FDs/mappings to `build_dir`).
  - Ensure `mcj-nos restore` succeeds on a clean build after `rm -rf app/build/mcj/debug/` without rewarming the 1.1 GB project zygote.
- Verify `MCJ_NOS_PROJECT=1 make apk-clean` on `memories` reuses the cached project zygote and completes in **~15–16 s** (`kt ~12 s`), with `zipalign -c -P 16 4` and `apksigner verify` passing.
