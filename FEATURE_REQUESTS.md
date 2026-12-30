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

## FR-11 (P0): Explicit 16 KB Page Alignment (`zipalign -P 16`) & Disable Redundant v1 JAR Signing for `minSdk >= 24`

**Current gap:** `src/android/android_packager.cpp` runs `zipalign -f -p 4` (4 KB alignment), so both `app/build/mcj/debug/aligned.apk` and `app/build/mcj/release/aligned.apk` **fail** `zipalign -c -P 16 4` (Android 15/16 16 KB page alignment requirement, off by 4096/8192/12288 bytes on uncompressed `.so` entries). The signed `memories.apk` only passes `-P 16` by accident because `apksigner` rewrites the entire ZIP to add unnecessary v1 JAR signing entries (`META-INF/ANDROIDD.SF`, `MANIFEST.MF`, `ANDROIDD.RSA` — ~62 KiB compressed / ~183 KiB raw) even though `minSdk = 26` only uses APK Signature Scheme v2+v3.

**Requested behavior:**
- Invoke `zipalign -f -P 16 4` (falling back to `-f -p 4` if an older `zipalign` rejects `-P 16`) so `aligned.apk` itself passes `zipalign -c -P 16 4`.
- Pass `--v1-signing-enabled false` to `apksigner` when `min_sdk >= 24` (skipping redundant v1 JAR signing, speeding up signing, and removing ~62 KiB of dead `META-INF/*.SF`/`MANIFEST.MF` entries).
- Verify signed Debug and Release APKs pass both `zipalign -c -P 16 4` and `apksigner verify --verbose` (v2+v3).

---

## FR-12 (P1): Native ABI Filtering (`abi_filters` in `mcj.toml` `[packaging]` & `--abi` CLI Flag)

**Current gap:** Uncompressed `.so` libraries across all 4 ABIs (`arm64-v8a` 4.77 MiB, `armeabi-v7a` 3.13 MiB, `x86` 5.89 MiB, `x86_64` 5.70 MiB = **19.49 MiB** total, dominated by ML Kit's `libbarhopper_v3.so`) account for **49.3%** of `memories` Debug APK (39.52 MiB) and **75.0%** of `memories` Release R8 APK (25.98 MiB).

**Requested behavior:**
- Support `abi_filters = ["arm64-v8a"]` under `[packaging]` in `mcj.toml` (and optional CLI override `--abi arm64-v8a[,armeabi-v7a]`) to filter `jni/<abi>/*.so` when staging AARs and `app/src/main/jniLibs`.
- Include the active ABI filter list in `base-payload.sig` so changing ABIs automatically invalidates the cached payload.
- Expected size impact on `memories` with `arm64-v8a`: Release APK `25.98 MiB` → **`~11.3 MiB`** (−56.6%), Debug APK `39.52 MiB` → **`~24.8 MiB`** (−37.3%).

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

---

## FR-15 (P2): Strip Non-Runtime Metadata & Empty Directory Entries in Release APKs

**Current gap:** `memories` Release APK still bundles ~310 non-runtime metadata files (~230 KiB compressed / ~670 KiB raw) including `google/protobuf/*.proto`, `google/firestore/v1/*.proto`, `META-INF/*.kotlin_module` (`material-icons-extended_release.kotlin_module` alone is 164 KiB raw), `*.version` files, and 39 empty directory entries (`assets/`, `assets/mlkit_barcode_models/`, etc.) in `base-payload.apk`.

**Requested behavior:**
- In `--release` packaging (matching AGP's default packaging excludes, while keeping `okhttp3/internal/publicsuffix/publicsuffixes.gz`, `META-INF/services/*`, and user-needed runtime resources intact):
  - Exclude `*.proto`, `META-INF/*.kotlin_module`, `META-INF/*.version`, `DebugProbesKt.bin`, and `META-INF/com.android.tools/**` by default (overridable via `[packaging]` in `mcj.toml`).
  - Pass `-D` to `zip` when staging payload entries so empty directory entries are not written into the APK.
