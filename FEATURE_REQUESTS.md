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

**Current status:**
- Chromium's `turbine.jar` (`com.google.turbine.main.Main`) AOT-compiles cleanly to a 16 MB ELF in 14.4 s (`1,205/3,735` classes), but immediately crashes in `Main.<clinit>` with `NoSuchMethodError: java/time/LocalDateTime.of(IIIIII)Ljava/time/LocalDateTime;`.
- Binary audit shows **43 unmodeled JDK stdlib signatures** in `turbine`, including core non-AP paths needed on every run: `java.time.LocalDateTime.of(IIIIII)`, `java.time.Duration.ofNanos(J)`, `java.util.jar.JarOutputStream.<init>`, `java.util.jar.JarEntry.<init>`, `java.util.LinkedHashMap.sequencedKeySet()` (JDK 21), `java.nio.file.FileSystems.{new,get}FileSystem(URI, ...)`, `Files.{newByteChannel,newDirectoryStream}`, and `Path.{resolve(Path),getFileSystem}`. *(Note: Turbine's `--processors`/`--processorpath` loads arbitrary annotation processors dynamically via `URLClassLoader`, which remains out-of-scope for closed-world AOT and is best served by `mcj-nos` — whereas non-AP header compilation targets are pure closed-world CLI invocations.)*
- Chromium's `trace_event_adder` (`build/android/bytecode/`) similarly hits `NoSuchMethodError: java/io/File.toURI()Ljava/net/URI;` (though it also relies on `URLClassLoader` for ASM `ClassWriter.getCommonSuperClass`), and `bundletool.jar` hits `NoSuchMethodError: java/text/BreakIterator.getLineInstance(Locale)`.

**Acceptance criteria:**
- *(Already landed via FR-25: `jrt:/`, `FileSystems.{new,get}FileSystem`, `Files.newDirectoryStream`, `Path.{resolve(Path),getFileSystem}`, and `File.toURI()`.)*
- Implement the remaining pure-Java/NIO/Jar/Time stdlib entries (`LocalDateTime.of`, `Duration.ofNanos`, `JarOutputStream`/`JarEntry`, `LinkedHashMap.sequencedKeySet`, `Files.newByteChannel`, `BreakIterator.getLineInstance`) so AOT-compiled `turbine.jar` runs non-AP header compilation (`--classpath android.jar --sources @files --javacopts --release 17 -- --output out.jar --gensrc_output gensrc.jar`) with SHA-256 parity against JDK 23.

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

## FR-37 (P1): Built-in Elastic `mcj-nos` Worker Pool & Ergonomic HotSpot GC/JIT Thread Clamping

**Current status:**
- `mcj-nos` currently supports single-shot stateless `restore` (with FR-27 `--cwd`/`--inherit-cwd` and FR-36 `--stdin-file`/`--forbid-prefix` global snapshot piggybacking), which gives **1.49–1.86×** end-to-end speedups on Chromium Android builds with zero daemon.
- However, Chromium Phase 6 tuning across `W = 4..64` workers (`71,605` live calls, `0` errors) proved two large wins that currently require an external Python pool harness:
  1. **HotSpot default thread storm on many-core hosts:** On a many-core Linux workstation, an unclamped OpenJDK 23 process spawns **many ParallelGC + C2 threads** and consumes **`472 MiB` RSS/worker** (hitting `1,643` OS threads / `52.9 GiB` RSS at `W = 64`). Clamping to **`-XX:ParallelGCThreads=2 -XX:CICompilerCount=2`** cuts per-worker RSS **`1.92×` (`472 -> 246 MiB`)** and eliminates L3/futex contention.
  2. **Small elastic `mcj-nos`-booted worker pool (`W = 8, gc = 2`) crushes both stateless `mcj-nos` and `W = 64`:** Concentrating `662–827` `javac`/`turbine` jobs onto `8` warm workers (`83–103` jobs/worker) with an `(dev/ino, mtime_ns, size)`-validated classpath JAR cache beats stateless 1-shot `mcj-nos` by **`1.33–2.57×` wall** and **`1.54–4.55×` CPU** — hitting **`111.59 s` (`3.10×` vs `346.14 s` stock, `4.59×` less CPU)** on clean 2,669-step Chromium Java+Kotlin+DEX+APK and **`38.37 s` (`4.64×` vs `177.92 s` stock)** on 1,117-step `base_sig` ABI fan-out at only **`13.0–17.6 GiB` peak RSS** (`255–597` threads).

**Acceptance criteria:**
- Apply ergonomic thread clamping (`-XX:ParallelGCThreads=2 -XX:CICompilerCount=2`, configurable) by default in `mcj-nos` JVM snapshot/runner launches so multi-process Ninja/Siso builds do not suffer `61`-thread/JVM storms.
- Add a first-class elastic `mcj-nos` worker-pool mode (e.g., `mcj-nos pool` over `AF_UNIX` sockets) that boots workers via `mcj-nos restore` on demand up to configurable `W` (default small, e.g. `min(8, nproc/2)`), supports per-worker `max_jobs` auto-recycling, idle auto-shutdown, clean `--status`/`--shutdown` controls, and optional `(dev/ino, mtime_ns, size)`-validated read-only classpath JAR caching.
- Demonstrate parity (exit codes, stdout/stderr, outputs) and `>= 1.5×` wall speedup over stateless 1-shot `mcj-nos` on a multi-hundred-step `javac`/`turbine` fan-out workload with bounded RSS and zero leaked processes after idle timeout.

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

## FR-39 (P1): Eliminate Multi-Thousand-Entry ZIP / Thread-Sync `sys` Contention in AOT `CustomD8` DEX Merge (`final_dex`)

**Current status:**
- With `59cfd2b` `--aot-opt=all` and FR-26's THP/arena/runtime fixes, AOT `CustomD8` (`--gc=stw`) now **beats OpenJDK 23 `-XX:TieredStopAtLevel=1` on every `.class`/`.jar -> .dex` workload** in Chromium: 4-class incremental `153 ms` vs `1,224 ms` (`7.99×`), `kotlin-stdlib-jdk8.jar` (`1,020` cls) `3.81 s` vs `4.48 s` (`1.18×`, `−40%` user CPU), and XL `byte-buddy.jar` (`5,966` cls) `2.73 s` vs `2.92 s` (`1.07×`, `sys` dropped `15.65 -> 1.99 s`).
- The **sole remaining workload** where AOT `CustomD8` trails JDK 23 is giant multi-thousand-DEX ZIP merges (`chrome_java.dex.jar`: 17 MB, `3,707` `.dex` entries -> single `classes.dex`, and `final_dex` `mergeddex.jar`):
  - JDK 23 (`TieredStopAtLevel=1`): **`3,284 ms`** wall, `7.23 s` user, `1.27 s` sys, `64,690` vol_cs, `416 MiB` RSS.
  - AOT `CustomD8` (`59cfd2b --aot-opt=all`, `--mcj-gc-arena=1G`): **`3,971 ms`** wall (**`−28%` LOWER user CPU: `5.19 s` vs `7.23 s`**), **but `5.04 s` sys (`4.0×` higher) and `341,747` voluntary context switches (`5.3×` higher)!**
- Inspecting `rt_ZipFile_getInputStream` (`src/native/runtime/mcj_rt_math_zip.cpp:2459-2504`) shows every entry currently performs two `pread_all` syscalls (`lhdr` + payload) plus heap `std::vector<uint8_t>` + `inflateInit2`/`inflateEnd` allocation/teardown, alongside high futex/context-switch traffic (`~92` vol_cs/entry) across D8's concurrent merge worker threads (`ExecutorService` / `Future` / `ZipFile` / allocator locks).

**Acceptance criteria:**
- Profile AOT `CustomD8` merging a `3,000+`-entry `.dex.jar` (e.g., `chrome_java.dex.jar` or a synthetic 4,000-entry multi-DEX archive) to isolate the exact source of the `5.0 s` `sys` time and `342k` `vol_cs` (`rt_ZipFile_getInputStream` `pread`/zlib churn vs. `ExecutorService`/monitor/allocator futex contention).
- Optimize `ZipFile` reading (e.g., read-only `mmap` backing for `ZipFile` + thread-local reusable `z_stream` / scratch buffer to eliminate per-entry `pread` syscalls and `inflateInit2`/`malloc` lock contention) and any hot thread-pool futex bottleneck identified by the profile.
- Beat JDK 23 `-XX:TieredStopAtLevel=1` (`< 3.28 s` wall, `< 2.0 s` sys, `< 100k` vol_cs) on the `3,707`-entry `chrome_java.dex.jar` merge so AOT `CustomD8` wins **100% of all `1,036` Chromium DEX targets** (including `final_dex`) without requiring fallback routing.
