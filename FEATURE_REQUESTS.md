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

## FR-28 (P2): `libmcj_rt.a` JDK Stdlib Gaps Hit by Chromium `turbine.jar` & `trace_event_adder`

**Current status (`642b3b4` + `d8fa178` `--jdk-home` + `e8452ef` `MCJ_BK_BYTEARRAY_INPUT_STREAM` landed; ONE single method left for Chromium `turbine.jar`!):**
- **`bundletool.jar` (`1.18.3`) now runs natively** (`642b3b4` `BreakIterator`: `version` `43.5 ms` vs `207.8 ms` JDK 23 = **`4.78×`**, `help` `38.0 ms` vs `211.2 ms` = **`5.56×`**).
- **Chromium's `turbine.jar` (`com.google.turbine.main.Main`)** — where **`824/830` (`99.3%`)** of `chrome_public_apk` `turbine.py` targets are pure non-AP (`processor_classes: []`) — compiles cleanly at `cfc950a` with `--jdk-home <JAVA_HOME>` (`16 MB` ELF), parses sources, AND **now parses all of `$JAVA_HOME/lib/ct.sym` (`--release 17`, 61 `module-info.sig` entries via `ByteReader$IndexedByteArrayInputStream`) cleanly in `71.4 ms`** (vs `377.9 ms` JDK 23)!
- **Only ONE remaining method blocks end-to-end execution:** `Main.bind:281` -> `LanguageVersion.sourceVersion()` -> `javax.lang.model.SourceVersion.<clinit>` -> `SourceVersion.getLatestSupported()` calls **`java/lang/Runtime.version()Ljava/lang/Runtime$Version;`** (throwing `NoSuchMethodError` because `java.lang.Runtime` is an authoritative `libmcj_rt.a` builtin without `version()`, even under `--jdk-home <JAVA_HOME>`). Note `SourceVersion.getLatestSupported()` calls `Runtime.version().feature()` (returns JDK major e.g. `23` or parsed from `java.version`).

**Acceptance criteria:**
- *(Already landed via FR-25, `642b3b4`, `d8fa178`, and `e8452ef`: `jrt:/`, `FileSystems`, `Files.newByteChannel`, `File.toURI()`, `LocalDateTime`, `Duration`, `JarOutputStream`/`JarEntry`, `InflaterInputStream`, `LinkedHashMap.sequencedKeySet`, `BreakIterator`, `URLClassLoader.getResourceAsStream`, `--jdk-home` `jmods`, and `MCJ_BK_BYTEARRAY_INPUT/OUTPUT_STREAM`.)*
- Bind `java.lang.Runtime.version()Ljava/lang/Runtime$Version;` (plus `Runtime$Version` or allow pure-Java `java.lang.Runtime$Version` from `java.base.jmod` alongside `rt_Runtime_version` returning `Runtime$Version.parse(...)`).
- Verify AOT-compiled `turbine.jar` (`--jdk-home <JAVA_HOME> --aot-opt=all`) runs Chromium's real non-AP header compilation (`--classpath ... --sources @files --javacopts --release 17 -- --output out.jar --gensrc_output gensrc.jar`, e.g. `path_utils_java`, `base_java`, `ui_no_recycler_view_java`) with **100% SHA-256 parity** against OpenJDK 23.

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

## FR-31 (P2): Investigate & Fix `$r8$lambda$` Synthetic Hash Divergence in AOT `D8 --lib <JDK_HOME>`

**Context / repro:**
- Running AOT-compiled `build-tools/34.0.0/lib/d8.jar` (`R8_8.2.2-dev`, `--gc=stw -O2`) on `CoreTest.java` + `OopAndLambdaTest.java` with `--min-api 26 --lib <jdk-17>` runs **8.1× faster than JVM** (`133 ms` vs `1,081 ms`) and produces a valid `dexdump -f`-passing `6,284`-byte `classes.dex` with identical bytecode and layout — **except** the synthetic lambda method hash suffix differs:
  - JVM: `test.OopAndLambdaTest.$r8$lambda$soEse6fUH0UWnSO5CKDQFoz7cI0`
  - AOT: `test.OopAndLambdaTest.$r8$lambda$ya_LadjfVEQRvBb2qsy9tG0Ekuw`
- All other classes, methods, registers, and instructions in `dexdump -d` are identical; only the hashed `$r8$lambda$<hash>` identifier diverges (pointing to a subtle difference in D8's synthetic hash input, `MessageDigest`/Guava `Hashing`, or `jrt:/` classfile metadata/order fed into synthetic naming).

**Acceptance criteria:**
- Identify why the `$r8$lambda$<hash>` suffix differs between JVM `D8` and AOT `D8` on `OopAndLambdaTest.java` (`--min-api 26 --lib <jdk-17>`).
- Fix the underlying divergence so AOT `D8 --lib <JDK_HOME>` achieves **100% bit-exact SHA-256 `classes.dex` parity** with JVM `D8` on lambda-containing inputs (and add a regression check).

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

**Current status:**
- Commits `82237bf..df1d454` landed Open-World Linux AOT plugins (`--open-world`, `--open-pkg`), sealed baked JAR plugins (`9c8653f`), and native `java.lang.reflect.Proxy` (`8a74921`), removing the dynamic-classloading and `Proxy` compile-time blockers for Chromium's `turbine.jar` (`802` steps), `javac` (`jdk.compiler.jmod`, `830` steps), and `manifest-merger.jar`.
- All three remain blocked at runtime by **pure-Java JDK module classes** missing from `libmcj_rt.a` (see also FR-28): `java.time.*` (`LocalDateTime`, `Duration`) in `java.base.jmod`, `javax.lang.model.*` / `javax.annotation.processing.*` / `javax.tools.*` (`64` classes in `turbine.jar`, `195` in `jdk.compiler.jmod`) in `java.compiler.jmod`, and `javax.xml.parsers.*` / `org.w3c.dom.*` in `java.xml.jmod`. Hand-stubbing hundreds of these classes in C++ (`mcj_rt_*.cpp`) does not scale.
- Two related `URLClassLoader` / baked-plugin edge cases also surfaced in `df1d454`:
  1. `rt_ClassLoader_getResourceAsStream` (`src/native/runtime/mcj_rt_reflect.cpp:655`) ignores `self` and only reads embedded host resources — it does not read entries from `URLClassLoader` JARs, breaking bytecode-inspection tools like Chromium's `trace_event_adder` (`MethodCheckerClassAdapter.java:149`: `jarClassLoader.getResourceAsStream(desc + ".class")`).
  2. Default-on sealed plugin baking (`9c8653f`, `src/native/aot_loader.cpp` `use_baked_jars`) retains **every** class of every secondary positional JAR whenever `URLClassLoader` is reachable. Passing a tiny wrapper + library JAR positionally (e.g., `mcj aot --main org.chromium.build.CustomD8 custom_d8.jar r8.jar`, where `r8.jar`'s `JdkClassFileProvider` references `URLClassLoader`) silently defeats tree-shaking on `r8.jar` unless `-cp r8.jar` or `--no-bake-plugins` is passed.

**Acceptance criteria:**
- Allow `mcj aot` to load and AOT-compile pure-Java (non-`native`) JDK classes on demand from `--jdk-home <JAVA_HOME>` (`jmods/java.{base,compiler,xml,...}.jmod`) as sealed core bytecode when not provided by `libmcj_rt.a`, while keeping `libmcj_rt.a` builtins authoritative for native/VM-intrinsic classes.
- Verify that AOT-compiled Chromium `turbine.jar` (non-AP and `--open-world` AP modes) and `manifest-merger.jar` run cleanly with bit-exact / semantically identical output vs. JDK 23 (and document remaining native gaps, if any, for `jdk.compiler.jmod` `javac`).
- Teach `rt_ClassLoader_getResourceAsStream` (and `getResource`) to look up entries in `McjUrlClassLoaderObj`'s JAR URLs before falling back to embedded resources.
- Emit a clear diagnostic (or gate full-JAR retention on explicit opt-in / actual `URLClassLoader.loadClass` / `META-INF/services` usage) so multi-JAR builds like `custom_d8.jar r8.jar` do not silently disable tree-shaking without warning.

---

## FR-40 (P1): Make `mcj-nos pool` + `McjNosToolWorker.java` Drop-In Ready for Chromium-Scale Multi-Target Builds

**Current status:**
- FR-37b (`dc1c25f`, `789f3bd`) landed a clean, tool-agnostic native C++ supervisor (`src/nos/pool.cpp`: single `poll()` loop, FIFO queue, `PR_SET_PDEATHSIG(SIGKILL)`, `SO_PEERCRED` UID check, `EMFILE` backoff, default `-W = clamp(nproc/2, 1, 8)`, verified live on Chromium OpenJDK 23.0.2 at `45.3 ms` cold / `17.3–19.9 ms` warm / `142 MiB` worker RSS).
- Code review against Chromium's `827`-target `compile_java.py` build identified concrete blockers in `runner/McjNosToolWorker.java` and minor polish gaps in `src/nos/pool.cpp` preventing direct drop-in adoption:
  1. **Whole-classpath-only cache (`runner/McjNosToolWorker.java:43,51`, `openJars`):** `next.equals(stamps)` drops and reopens the entire `StandardJavaFileManager` whenever consecutive targets differ by even one JAR (yielding ~0% cross-target hit rate across Chromium's `827` targets), double-opens every JAR on miss (manifest `Class-Path` scan + `StandardJavaFileManager`), keeps up to `963` JAR file descriptors open while idle (`EMFILE` risk under `ulimit -n 1024`), and calls `close()` discarding the entire cache on any compile error.
  2. **Chromium `javac` CLI compatibility (`runner/McjNosToolWorker.java:85,116,159`):** Rejects `@argfiles` (L85); forwards `-J*` launcher flags directly to `javac.run()` (which rejects e.g. `-J-XX:+PerfDisableSharedMem`); option allowlist (L116) omits `--release`, `-encoding`, `-sourcepath`, `-Xlint:*`, `-XD*`, and `--add-exports` (silently setting `cache = false` on 100% of Chromium `javac` invocations); unconditionally appends `-classpath .` (L159) even when unset; and warmup omits `--release 17` (`ct.sym`).
  3. **108-byte `sun_path` limit & stale custom socket recovery (`src/nos/pool.cpp:116,160`):** Default `IMAGE/.pool/control.sock` fails on deep build paths; and with `--socket`, L160 refuses to unlink a stale socket/pidfile left after `SIGKILL` even when holding `LOCK_EX` on the owned `0700` directory and verifying `S_ISSOCK` + `st_uid == getuid()`.
  4. **Lifecycle ergonomics & telemetry (`src/nos/pool.cpp:256,274`):** Foreground-only `pool start` forces build hooks (like Chromium's `build_utils.CheckOutput()`) to wrap the whole Ninja/Siso invocation instead of lazy auto-starting; `--shutdown` fails when already stopped; `pool start` does not expose `--inherit-cwd` for restored workers (L256); and `--status` (L274) reports `rss_kib` without summed OS `threads=` (needed to catch unclamped `ParallelGCThreads` storms).

**Acceptance criteria:**
- Replace `McjNosToolWorker.java`'s whole-classpath `StandardJavaFileManager` cache with a bounded **per-JAR** in-RAM LRU byte cache keyed on `(dev/ino, mtime_ns, size)` that closes `ZipFile` immediately (zero idle JAR FDs), persists across compile errors, and intercepts `-classpath` before `Locations.SearchPath` for high cross-target hit rates across heterogeneous targets.
- Update `McjNosToolWorker.java` to expand `@argfiles`, strip `-J*` launcher flags, permit `--release`, `-encoding`, `-sourcepath`, `-Xlint:*`, `-XD*`, and `--add-exports` on the cached path, avoid injecting `-classpath .` when unset, and warm `--release 17` (`ct.sym`) before checkpoint.
- In `src/nos/pool.cpp`, automatically hash the socket path into `$XDG_RUNTIME_DIR` or `/tmp/mcj-nos-<uid>/` when `IMAGE/.pool/control.sock` exceeds the `sun_path` limit, and safely unlink stale `0600` owned custom sockets/pidfiles under `LOCK_EX`.
- Add opt-in `pool start --daemon` (and/or `pool run --autostart`), make `--shutdown` idempotent (exit `0` when already stopped), expose `--inherit-cwd` on `pool start`, and report summed `threads=` in `--status`.
