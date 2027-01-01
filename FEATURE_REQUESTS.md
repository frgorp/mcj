# Feature Requests for `mcj`

---

## FR-8 (P0): Native AOT `d8` / `r8` Execution (SDK-Tool Phase B in `libmcj_rt.a`)

**Current status (Phase B5 + B6-A + B6-B complete):**
- **`D8` runs 100% natively** (`Hello`, `gson` **`0.34 s`** vs `1.53 s` JVM 17 = **`4.5×` faster**, bit-exact SHA-256; XL `byte-buddy` `3.62 s` @ `969 MiB` RSS at `512M` / `3.21 s` at `4G`; `core-1.13.1`, 20-JAR `memories`, `dexdump -d` OK).
- **`R8` runs 100% natively end-to-end**, including full 154-JAR `memories` (`--mcj-gc-arena=4G`, `--aot-opt=all`): **`154.42 s`** `rc=0` (**`2.59×`** faster than `399.27 s` pre-B5 baseline; **`479.1 s` user CPU = `−25.4%` less than JVM 17 `641.9 s`**, `21.3 s` sys, `773k` vol_cs, `15.2 s` dtor, `7.79 GiB` RSS, `dexdump -f` OK `9,149,472 B` `11,174 cls / 53,869 mth` bit-exact across runs). Beats JVM 17 wall-clock on `Hello` (`0.81 s` vs `1.93 s`), `gson` (`2.06 s` vs `5.14 s`), and `mem20` (`6.30 s` vs `10.11 s`), with `mem120` at `18.89 s`.
- **Remaining gap:** Close the remaining multi-core wall-clock gap on full 154-JAR `memories` vs quiet JVM 17 (`154.42 s` vs `70.12 s` wall, despite `−25.4%` lower total user CPU).

**Remaining acceptance criteria:**
- `r8 --release --min-api 26 ...` shrinks and dexes full 154-JAR `memories` end-to-end natively with `--no-java-fallback` faster than JVM `R8` (`< 70 s` wall) and passes `dexdump -f`.

---

## FR-26 (P1): Fix Multi-Threaded `--gc=stw` Race Crash & Reduce XL D8 `sys`/Locking Overhead

**Current status (Phase B5-B + THP + B6-B + STW/OpenSSL fixes landed):**
- **STW GC & exit-race hardening landed:** Fixed `visit_conservative` arena-gap UAF (`ae6791a`), `TreeMap`/`TreeSet` `Iterator.remove` infinite loop & libstdc++ `emplace_hint` UAF (`de0ac10`), monitor/`Thread.join`/`Arrays.sort`/`ZipFile`/`Map` `McjGcKeep` roots (`8d23e37`), and OpenSSL 3 `atexit()` worker-thread race (`fb282e2`, `OPENSSL_INIT_NO_ATEXIT`). Verified with `100/100` `d8gson`, `30/30` `mem154` (incl. `128M`/`256M` low-arena & `0xDE` slab-poisoned runs), and `35.8M`-op 12-thread poisoned STW GC stress.
- **XL throughput (`byte-buddy.jar`, 5,966 classes, 9 MB — ~4.5–5.0 GiB total alloc, ~50 MiB live):**
  - Landed 2 MiB-aligned `MADV_HUGEPAGE` arenas (`>= 2 MiB`), 4-tier inline-tail `McjArrayStorage`, flat GC-managed `McjMapImpl`, `McjListVec`, thin-lock CAS monitors, waiter-gated `ConcurrentKeyGuard`, seqlock `IdentityHashMap`, 16-stripe sharded `CHM`, and `pending_dtors` trimming (`--aot-opt=all`):
    - `100M`: `8.33 s` -> **`4.72 s`** (`458 MiB` RSS, `sys 1.81 s`, `59k` vol_cs, `dtor 1.21 s`).
    - `512M`: **`3.62 s`** (`969 MiB` RSS, `sys 1.75 s`, `83k` vol_cs, `dtor 0.97 s`) — already matches JDK 23 `-XX:TieredStopAtLevel=1` (`3.64 s`, `937 MiB`).
    - `4G`: `5.92 s` -> **`3.21 s`** (`3,636 MiB` RSS, `sys 1.94 s`, `69k` vol_cs, `dtor 0.18 s`).
- **Remaining gap:** Run dedicated `100/100` low-arena `jsoup` & `byte-buddy` soak + direct same-host JDK 23 `-XX:TieredStopAtLevel=1` comparison (`--aot-opt=default` `512M` is currently `4.02 s` @ `867 MiB`, `--aot-opt=all` is `3.62 s` @ `969 MiB`), and investigate any rare `<1–5%` `mem154` flake via optional crash-IP telemetry.

**Acceptance criteria:**
- Confirm `100/100` clean runs on `jsoup` and `byte-buddy` with `--mcj-gc-arena=100M..512M` and ASan/TSan checks.
- Match or beat JDK 23 `-XX:TieredStopAtLevel=1` (`<= 3.6 s`) at `< 1.5 GiB` RSS on XL 5,966-class D8 (including under default `--aot-opt`).

---

## FR-29 (P2): Preloaded `mcj-nos` Zygote Support for `mcj aot` Binaries

**Context / motivation:**
- Cold `mcj aot` startup is already ~2 ms, and `mcj-nos` is a generic Linux `x86_64` ELF checkpoint/restore engine (not JVM-specific).
- While `mcj-nos` does not help tiny CLIs or huge single-shot `R8` runs, Chromium-scale Ninja/Siso builds launch thousands of short-lived `CustomD8 --lib <JDK_HOME>` / `D8 --lib android.jar` / `turbine --classpath android.jar` invocations that each repeat `<clinit>` initialization, `android.jar` / ~70 `.jmod` (27,202-class) indexing, and R8 `DexItemFactory` setup (e.g., AOT `D8 --lib jdk-17` on a 6 KB test JAR takes `~232 ms`).

**Scope / design direction:**
- Verify `mcj-nos` checkpoint/restore on `mcj aot` binaries (single-threaded idle boundary after init, `stdin` `@args` handoff, reusing FR-27's `--cwd` / `--inherit-cwd` across `out/<dir>` trees, zero persistent daemon or sockets).
- Rely on `mcj-nos` dumping only resident anonymous pages (so large untouched `--mcj-gc-arena` reservations do not bloat the image), calling `System.gc()` + `MADV_DONTNEED` before checkpoint to keep the snapshot in the tens-of-MB range (vs ~492–598 MB compacted HotSpot images).
- Support both a generic pre-`main()` checkpoint hook (for `<clinit>`-only tools) and a small reusable wrapper for library-preloaded tools (e.g., pre-opening `JdkClassFileProvider` / `ArchiveClassFileProvider` + `DexItemFactory` once before checkpoint).

**Acceptance criteria:**
- A `mcj aot`-compiled `D8 --lib <JDK_HOME>` (or `android.jar`) zygote checkpoints cleanly under `mcj-nos`, restores across multiple `out/<dir>` directories via `--cwd` with bit-for-bit DEX parity vs cold AOT `D8`, runs significantly faster than cold AOT `D8 --lib` (target: eliminate repeated `--lib` indexing overhead), and stays well under 100 MB on disk with zero background daemons.

---

## FR-33 (P2): Optimize Large-APK (~300 MB) `apksigner` AOT Throughput (`MessageDigest` / Chunked I/O)

**Current status:**
- On small and medium APKs, AOT-compiled `apksigner.jar` (`--gc=none`) crushes JDK 23: **21.3 ms** vs `473.1 ms` (**22.2× faster**) on a 50 KB APK and **82.9 ms** vs `688.6 ms` (**8.3× faster**) on a 20 MB APK, with bit-for-bit identical v2+v4 output.
- However, on a full standalone ~300 MB Chromium `ChromePublic.apk` (`incremental_install=false`, v2 + v4 `.idsig` signing), `apksigner[aot]` took **2.00 s** (making `apkbuilder+apksigner` **5.46 s** vs **4.53 s** on stock JDK 23 — ~0.93 s slower than HotSpot).
- `src/native/runtime/mcj_rt_security.cpp:900-950` already delegates `MessageDigest.update` to OpenSSL `EVP_DigestUpdate`, so the ~300 MB throughput gap likely stems from large-file I/O / `FileChannel` / `ByteBuffer` / `RandomAccessFile` copying in `mcj_rt_io.cpp`, `apksig` v2/v4 1 MiB chunk-hashing worker/dispatch overhead, or OpenSSL SHA-256 vs. HotSpot SHA-NI intrinsic efficiency on large buffers.

**Acceptance criteria:**
- Profile AOT `apksigner sign` (v2 + v4) on a 300 MB APK against OpenJDK 23 to pinpoint whether time goes to `MessageDigest` hashing, `FileChannel`/`ByteBuffer` I/O copies, or AOT dispatch/allocation in `apksig` loops.
- Close the throughput gap so AOT `apksigner` matches or beats JDK 23 on ~300 MB APKs (while preserving bit-for-bit identical APK and `.idsig` output).

---

## FR-38 (P1): On-Demand Pure-Java JDK Module Bytecode Compilation (`jmods/*.jmod`) & `URLClassLoader` Polish for Open-World AOT

**Current status (`8f0e0e0` + `a1039dd` + `ac6257d` landed; `turbine.jar` runs bit-exact, `manifest-merger.jar` & `javac` remain blocked on missing native methods):**
- On-demand `--jdk-home <JAVA_HOME>` `.jmod` pure-Java loading (`java.{base,compiler,xml,...}.jmod`), `URLClassLoader.getResourceAsStream`/`getResource` JAR lookup (unblocking bytecode-inspection tools like `trace_event_adder`), and the `use_baked_jars` tree-shaking guard have landed (`8f0e0e0`).
- Combined with `ByteArrayInputStream`/`ByteArrayOutputStream` protected fields (`b6642ad`, `af27ba1`) and `Runtime.version()`/`Runtime$Version` + `List extends SequencedCollection` (`a1039dd`, `ac6257d`), AOT-compiled Chromium **`turbine.jar` runs end-to-end with bit-exact SHA-256 parity** against OpenJDK 23 in both non-AP mode and scoped `--open-pkg` AP mode on `--release 17` fixtures.
- **Remaining gap:** Two larger Open-World targets still hit unimplemented JDK `native` methods inside loaded `.jmod` classes:
  - **`manifest-merger.jar`**: `56` reachable native methods across `20` classes (including `InetAddress`, `Module`/`ResourceBundle`, `StackWalker`/`Continuation`, `Unsafe`).
  - **`javac` (`jdk.compiler.jmod`)**: `65` reachable native methods across `21` classes.

**Remaining acceptance criteria:**
- Implement or stub the remaining native JDK methods required for `manifest-merger.jar` so AOT-compiled `manifest-merger.jar` runs cleanly with semantically identical output vs. OpenJDK 23.
- Document or resolve the remaining native gaps for `jdk.compiler.jmod` `javac`.

---

## FR-41 (P1): Optimize AOT `CustomD8` Throughput on ~1,000-JAR `final_dex` Merges (`chrome_public_apk.mergeddex.jar`)

**Current status:**
- FR-39 (`214da27`, `3833332`) eliminated the `McjMonitor`/`McjExecutorObj` futex convoy and `mmap`-backed `ZipFile`, making AOT `CustomD8` (`--gc=stw --aot-opt=all`) beat OpenJDK 23 `-XX:TieredStopAtLevel=1` on single-archive multi-thousand-entry merges (`chrome_java.dex.jar`: 1 JAR, `3,707` `.dex` entries -> `3.34 s` vs `3.70 s` JDK 23 = `1.11×`, `−47%` user CPU, `17.7×` fewer vol_cs).
- However, on Chromium's real full-APK `final_dex` target (`chrome_public_apk__final_dex`, merging **`~1,013` separate `.dex.jar` archives** into `chrome_public_apk.mergeddex.jar` on the critical path of standalone/clean `chrome_public_apk` builds), AOT `CustomD8` (`--mcj-gc-arena=512M`) still takes **`25.1–26.3 s`** vs. **`17.8 s`** Stock JDK 23 (`TieredStopAtLevel=1`) and **`~9–10 s`** C2-warmed pooled `d8` (`1.4×` slower than cold JDK 23, `~2.6×` slower than pooled `d8`).
- Because `final_dex` opens ~1,013 distinct `ZipFile`s and performs a huge cross-DEX global merge/dedup + large multi-DEX output write, the bottleneck likely shifts from single-ZIP contention to per-archive `mmap`/`munmap`/`madvise(MADV_WILLNEED)` overhead across 1,013 JARs, global merge GC/allocation pressure (`512M` arena pause/sweep cost on large live DEX IR), or multi-DEX writing/sorting.

**Acceptance criteria:**
- Profile AOT `CustomD8` (`--gc=stw --aot-opt=all`) on a ~1,000-JAR multi-DEX merge (repro: Chromium `chrome_public_apk__final_dex` or a synthetic 1,000-JAR `.dex.jar` merge) vs. OpenJDK 23 `-XX:TieredStopAtLevel=1` (`wall`, `usr`, `sys`, `vol_cs`, `MCJ_GC_STATS=1`, `perf`/`strace` breakdown).
- Eliminate the ~1,000-JAR merge regression so AOT `CustomD8` matches or beats Stock JDK 23 (`<= 17.8 s` on `chrome_public_apk__final_dex`, target `<= 12 s`), enabling 100% AOT `CustomD8` across all `1,036` Chromium DEX targets without needing an `aot_d8_max_inputs` fallback threshold.

---

## FR-43 (P1): Multi-Tool `McjNosToolWorker` + In-RAM Fused `javac -> D8` Mode on `mcj-nos pool`

**Current status:**
- `src/nos/pool.cpp` is already tool-agnostic (`R` opaque frames + `--exec` direct-exec workers), and `runner/McjNosToolWorker.java` + `runner/McjNosTurbineWorker.java` now cover `javac` and `turbine` separately.
- However, `McjNosToolWorker.java` is hardcoded to `javac` only (`ToolProvider.getSystemJavaCompiler()`), forcing builds that run `javac`, `turbine`, and `d8` (including Chromium's 828 1-to-1 `compile_java -> dex` targets where minSdk 29 library `__dex` needs only its own `.javac.jar` + `.compliment.jar`) to maintain 3 separate pools (`~23` workers) with duplicated classpath JAR caches and `.javac.jar` zip -> disk -> re-read round-trips between `javac` and `D8`.
- Live Chromium prototype proof (`PoolFusedRunner` on `cd7f6c2`, `368 MiB` image, `42.2 ms` restore, `gc=2, ci=2`, single `(fileKey, mtime_ns, size)` `byte[]` `JarCache` shared zero-copy between `javac` and `D8`, with `--exclude-r` keeping `R$*.class` on D8's classpath provider):
  - `tab_java` 1f (`558` CP JARs): **`41.6 ms`** (`58×` vs Stock `2,415.8 ms`, `3.6×` vs separate FR-40+AOT `149.3 ms`).
  - `base_java` 1f (`53` CP JARs): **`77.7 ms`** (`28×` vs Stock `2,177.3 ms`, `2.4×` vs separate FR-40+AOT `183.9 ms`).
  - `chrome_java` 1f (`963` CP JARs): **`171.7 ms`** (`29.5×` vs Stock `5,056.7 ms`, `2.4×` vs separate FR-40+AOT `412.8 ms`).
  - `chrome_java` 10f (`963` CP JARs): **`316.1 ms`** (`14.6×` vs Stock `4,629.3 ms`, `1.9×` vs separate FR-40+AOT `591.2 ms`).
  - Achieved **`9/9` 100% SHA-256 parity** across small, medium, and clean `chrome_java` (`1,804` files / `3,708` dex) while collapsing 3 pools (`23 -> ~8–12` workers, ~half RAM).

**Acceptance criteria:**
- Extend `McjNosToolWorker.java` (or add a unified multi-tool worker on `mcj-nos pool`) with a tool selector supporting `javac`, `turbine`, `d8`, and compound `fuse-javac-d8` sharing a single bounded `(fileKey, mtime_ns, size)` `byte[]` `JarCache`.
- In `fuse-javac-d8`, hand freshly compiled `.class` bytes directly in RAM from `javac` to `D8` (supporting `--exclude-r` / compliment JARs so `R$*.class` stays on D8's classpath provider, plus optional concurrent background thread writing/patching `.javac.jar` while `D8` runs).
- Verify 100% SHA-256 parity on both `.javac.jar` and `.dex.jar` (incremental 1-file, 10-file, and clean targets) and `>= 2×` faster incremental `javac + dex` wall latency than separate `javac` + `D8` invocations.

---

## FR-44 (P1): Large-Input Scaling in AOT `CustomD8` (`> 5k` Classes) & AOT `turbine_stw` (`> 1.3k` `.java` Files)

**Current status:**
- On small-to-medium single-archive inputs, AOT `CustomD8` and AOT `turbine_stw` (`cd7f6c2`, `--gc=stw --aot-opt=all`) crush cold OpenJDK 23 (`2.9–8.5×` wall, `14–33×` less CPU).
- However, Chromium Phase 8 single-JAR horizontal mega-bundle scaling measurements (`--mcj-gc-arena=1G..2G`, zero FR-41 multi-JAR open overhead) revealed sharp throughput cliffs on large single-archive inputs vs. Stock OpenJDK 23:
  - **AOT `CustomD8` vs. Stock JDK 23 (`TieredStopAtLevel=1`):**
    - `2.4k` classes: **`5.02 s`** vs `5.43 s` (`1.08×` — faster)
    - `6.0k` classes: `17.58 s` vs `11.31 s` (`0.64×`)
    - `10.2k` classes: **`22.86 s` vs `12.86 s` (`0.56×`)**
    - `38.9k` classes: **`76.18 s` vs `36.19 s` (`0.48×`)**
  - **Single-threaded AOT `turbine_stw` vs. Stock JDK 23 / pooled `turbine`:**
    - `1.3k` `.java` files: `1.60 s` vs `0.86 s` pooled
    - `5.6k` `.java` files: `5.22 s` vs `3.96 s` Stock / `1.95 s` pooled
    - `11.7k` `.java` files: **`30.45 s` vs `11.99 s` Stock (`0.39×`)**
- Likely causes include STW GC arena/mark-sweep overhead as live IR grows into hundreds of MiB (`--gc=stw`) plus AOT virtual-dispatch/collection throughput lagging HotSpot C2/Tiered1 on long single-threaded or mega-archive passes.

**Acceptance criteria:**
- Profile AOT `CustomD8` (`10k–39k` single-JAR classes) and AOT `turbine_stw` (`5k–12k` `.java` files) with `MCJ_GC_STATS=1` and `perf` against OpenJDK 23 to separate STW GC pause time from hot-loop codegen/runtime overhead.
- Close the large-input gap so AOT `CustomD8` matches or beats Stock JDK 23 at `10k+` classes (`<= 12.9 s`) and AOT `turbine_stw` / `McjNosTurbineWorker` matches or beats Stock JDK 23 at `5k+` `.java` files (`<= 3.9 s`).

---

## FR-45 (P2): Resilient `mcj-nos` Checkpoint Invalidation & `LC_ALL=C.UTF-8` Default

**Current status:**
- On Linux hosts with routine package updates, an OS update to `/usr/lib/locale/locale-archive` (observed live on our benchmark host) silently invalidated existing `mcj-nos` checkpoints whose JVM had mmapped `/usr/lib/locale/locale-archive`, causing `mcj-nos pool run` to fail with an opaque `rc=125` (`worker exited`) without identifying the stale backing file.
- Meanwhile, checkpoints created with `LC_ALL=C.UTF-8` (avoiding `locale-archive` mmap entirely) survived the same host update completely untouched.

**Acceptance criteria:**
- Default `mcj-nos checkpoint` (or document and offer a flag/default in JVM runners) to `LC_ALL=C.UTF-8` so snapshots avoid mmapping mutable system `/usr/lib/locale/locale-archive` whenever the caller does not require a specific host locale.
- When `mcj-nos restore` rejects an image due to a modified backing file (size/mtime/inode mismatch), print the exact mismatched path to stderr and propagate a distinct stale-image exit code (`42`, separate from generic worker crash `125`) through `mcj-nos pool` so build wrappers / `--autostart` can automatically re-checkpoint instead of failing or falling back blindly.

---

## FR-46 (P2): Incremental / Cached-AST Mode for Pooled `turbine` (`McjNosTurbineWorker`)

**Current status:**
- Upstream `turbine.jar` has no partial/incremental mode: even with FR-42's persistent `McjNosTurbineWorker` caching `ct.sym` and classpath JARs, editing a single line in a large target like Chromium's `chrome_java` (`1,624` `.java` files) still forces Turbine to re-parse and re-bind all `1,624` source files (`~1.0 s` on every 1-file edit — and `5–30 s` on coarser multi-thousand-file bundles).
- Because `McjNosTurbineWorker` already keeps persistent state and `(fileKey, mtime_ns, size)` validation in memory across invocations, caching parsed `Tree.CompUnit` ASTs (or per-source header symbols) keyed by `(fileKey, mtime_ns, size)` inside the persistent worker would skip re-lexing/re-parsing the `99.9%` of unchanged `.java` files on incremental edits.

**Acceptance criteria:**
- Add an opt-in `(fileKey, mtime_ns, size)`-validated `Tree.CompUnit` AST cache (bounded LRU) in `runner/McjNosTurbineWorker.java` so unchanged `.java` files in repeated invocations skip disk read + lex + parse while always re-running binding/ABI emission for exactness.
- Verify **100% SHA-256 parity** on `.turbine.jar` and `.gensrc.jar` vs. clean `turbine` across 1-file body edits, signature edits, file additions/deletions, and in-place mutations, and measure wall-clock reduction on `1,600+`-file targets (target: `>= 2×` faster on 1-file incremental edits).
