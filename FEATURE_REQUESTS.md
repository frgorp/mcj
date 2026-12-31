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

## FR-21 (P1): Incremental App DEX Compilation (`485 ms → ~50 ms` on 1-File Edits)

**Current gap:** With `mcj-nos` (FR-18..FR-20) cutting `memories` 1-file `.kt` compilation down to `~1.00 s`, re-translating all 1,703 app `.class` files to `classes.dex` from scratch (`dex=485 ms`) is now **25.5%** of the entire `1.90 s` edit-to-APK loop, even when only 1–3 `.class` files changed.

**Requested behavior:**
- Cache per-class translated Dalvik IR / pre-lowered DEX class records under `app/build/mcj/<variant>/dex-cache/` keyed on each `.class` file's content hash (plus `mcj-dex` format version).
- On incremental builds, re-translate only modified/new `.class` files, drop deleted classes, and assemble `classes.dex` directly from the cached per-class records.
- Target reducing incremental `dex` time on `memories` from **~485 ms → < 60 ms** (pushing 1-file edit → signed APK from **1.90 s → ~1.45 s**), with `dexdump -d` / `dexdump -f` parity.

---

## FR-22 (P1): Cache R8 Release Output Independently of `--abi` / Signing

**Current gap:** Running `mcj build <dir> --release --apk ...` followed by `mcj build <dir> --release --abi arm64-v8a --apk ...` (or re-packaging/re-signing a release APK with `kt=0 ms` and unchanged inputs) currently re-runs the entire **~90–98 s R8 shrinking pass**, even though R8's DEX and shrunk-resource outputs are completely ABI-independent.

**Requested behavior:**
- Write a content signature (e.g. `r8-output.sig`) covering app `.class` files, dependency JARs, ProGuard/R8 rules (project + consumer), and linked resources — **excluding** `--abi` and signing keystore/output APK path.
- Reuse cached R8 `classes*.dex` and shrunk/optimized resources whenever `r8-output.sig` matches, jumping straight to ABI-filtered payload assembly, `zipalign -P 16`, and `apksigner`.
- Target reducing release ABI switches / repacks from **~98 s → < 1–2 s**.

---

## FR-23 (P2): Auto-Prune Stale `mcj-nos` Zygote Images Under `<cache>/nos*/`

**Current gap:** Each rebuild of `mcj-nos`, `runner/mcj-kotlin-runner.jar`, or project dependency update writes a new ~300 MB–1.2 GB image directory under `~/.cache/mcj/nos/` or `~/.cache/mcj/nos-proj/` while leaving all superseded images on disk indefinitely. A single day of active development easily accumulates 4–6+ GB of orphaned zygote images.

**Requested behavior:**
- Automatically evict stale zygote images under `<cache>/nos/` and `<cache>/nos-proj/` during warmup (under lock, skipping any image whose `.lock` is currently held by a live process):
  - Remove images whose `.key` references an older `nos_sig` (superseded `mcj-nos` binary) or whose `meta.bin` fails header/boot-ID checks.
  - Enforce a simple LRU cap (e.g. keep the N most recently used images per directory or total size budget, configurable via env e.g. `MCJ_NOS_MAX_IMAGES`).
- Preserve `--clean-global-cache` full wipe behavior.
