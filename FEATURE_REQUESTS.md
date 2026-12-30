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

## FR-9 (P1): Multi-DEX Splitting & `invokedynamic` Desugaring in Native C++ `mcj dex`

**Current gap:** `mcj dex` (`src/dex/class_to_dex.cpp`) translates `memories`'s own 1,703 app classes to `classes.dex` in ~450 ms natively in C++, but cannot yet pre-dex the 156 third-party Maven dependency JARs (`androidx.*`, Compose, Firebase, Guava, MLKit, CameraX) because those JARs exceed the 65,536-ref single-DEX limit and contain Java 8+ `invokedynamic` (`LambdaMetafactory`, `StringConcatFactory`) and interface default/static methods. As a result, `android_packager.cpp` still relies on `d8` (~51 s on clean builds) for library pre-dexing.

**Requested behavior:**
- Add automatic **multi-DEX splitting** (`classes.dex`, `classes2.dex`, ...) to `mcj dex` / `compile_classes_to_dex()` whenever method/field/type IDs approach 65,536.
- Add Java 8+ **`invokedynamic` desugaring** (`LambdaMetafactory` → synthetic lambda classes, `StringConcatFactory` → `StringBuilder`) in `class_to_dex.cpp` for pre-compiled third-party `.class`/`.jar` files.
- Use native C++ `mcj dex` in `android_packager.cpp` for debug library pre-dexing (eliminating the `d8` dependency for debug APKs completely).

---

## FR-10 (P1): Global Content-Addressed `lib-dex` Cache (`~/.cache/mcj/lib-dex/`)

**Current gap:** `android_packager.cpp` stores pre-dexed dependency library DEXes under per-project `app/build/mcj/<variant>/lib-dex/`. Running `make apk-clean` (`mcj build --clean`) wipes `app/build/mcj/` and forces `d8` to spend **~51 s** re-dexing the exact same 156 unchanged Maven dependency JARs (making `make apk-clean` take ~100 s instead of ~47 s).

**Requested behavior:**
- Cache pre-dexed library DEX shards globally under `~/.cache/mcj/lib-dex/<dep-sig>/` (matching `aar-unpacked` and `aar-flat`), or per-artifact intermediate DEXes under `~/.cache/mcj/predex/`, so clean project builds (`--clean`) reuse already-dexed Maven dependencies instantaneously without re-running `d8` (and add a `--clean-global-cache` flag only if someone explicitly wants to purge `~/.cache/mcj/`).
