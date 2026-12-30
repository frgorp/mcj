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

## FR-13 (P1): Wire Up `non_transitive_r_class = true` (Eliminate Duplicate Transitive `R$*` DEX Shards)

**Current gap:** `non_transitive_r_class` is parsed in `src/android/mcj_toml.cpp` (`cfg.non_transitive_r_class`, defaulting to `true`), but `android_packager.cpp` still generates transitive `R.java` across every AAR package. In `memories` Debug APK, `classes.dex`, `classes2.dex`, and `classes3.dex` are **entirely** duplicate transitive `R$*` classes (**1,789 classes, 194,629 field IDs**, only 1,891 methods, 3.74 MiB raw / 0.48 MiB compressed), pushing `com.frgorp.memories` classes all the way out to `classes9.dex`.

**Requested behavior:**
- Honor `non_transitive_r_class = true` during `aapt2 link` / `R.java` generation (`--non-final-ids` / per-AAR `R.txt` scoping) so each AAR `R` class only declares resources defined in that AAR.
- Eliminate the 3 bloat `R$*` DEX shards in Debug builds (reducing cold `lib-dex` time and DEX count) and consider placing app DEX classes in `classes.dex` ahead of library shards.

---

## FR-14 (P2): Wire Up `shrink_resources = true` & `aapt2 optimize` for Release Builds

**Current gap:** `shrink_resources = true` is parsed in `src/android/mcj_toml.cpp` (`cfg.shrink_resources`), but is currently a no-op: `res/` (443 files, 0.56 MiB) and `resources.arsc` (797,048 bytes) are byte-for-byte identical between `memories` Debug and Release APKs.

**Requested behavior:**
- When `--release` and `shrink_resources = true` are set:
  - Run `aapt2 optimize` (`--collapse-resource-names`, `--shorten-resource-paths`, sparse encoding when `min_sdk >= 32` or configurable) on the linked APK before packaging.
  - Prune unreferenced resources using R8's `--resource-input` / `--resource-output` (or `--android-resources` shrinking pipeline) when available.
