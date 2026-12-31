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

## FR-36 (P1): Eliminate `mcj-nos` First-Build Double-Compile Penalty (Piggyback Snapshot on First Real Build + Reusable Warm Snapshot)

**Context / current gap:**
- Currently (`src/kotlin/kotlin_runner.cpp:1149`, `runner/McjKotlinRunner.java`), when no project zygote exists yet in `~/.cache/mcj/nos-proj/<hash>/`, `mcj-nos` performs a throwaway scratch warmup before running the real compilation:
  1. `run_nos_checkpoint` launches `McjKotlinRunner` in `/tmp/mcj-nos-warm-*`, runs **1 full compile of all project `.kt` files + 2 incremental edits**, deletes `/tmp/mcj-nos-warm-*` (discarding all compiled `.class` outputs), runs GC, and checkpoints.
  2. Immediately afterward, `run_nos_restore` restores that snapshot and runs **a second full compile** of the project to write the real `.class` outputs.
- Because the scratch compile is thrown away, the very first build of a project/variant pays **~2× full Kotlin K2 compilation cost** (plus 2 warmup incremental edits) and feels painfully slow.
- Similarly, switching to a new project/variant or updating a dependency invalidates `~/.cache/mcj/nos-proj/<hash>/` and triggers a cold JVM startup + throwaway warmup all over again, even if a warm generic/previous Kotlin+plugins snapshot already exists on disk.

**Requested behavior:**
1. **Piggyback snapshot on the first real build (single compile, zero throwaway work):**
   - When no exact project zygote exists yet, run the **real** first compilation inside `mcj-nos checkpoint` (writing real `.class` outputs and `ic-work` caches directly to the project's output/build directories), then release/close any FDs and mmaps referencing mutable project build directories, run GC/settle, and checkpoint the already-warmed JVM into `~/.cache/mcj/nos-proj/<hash>/` at the end of that single run.
   - If the first real compile fails with user syntax/type errors, report the errors normally and skip checkpointing (without poisoning `.fail`).
2. **Reuse an existing warm snapshot even for the first build:**
   - Support bootstrapping a first build from an existing compatible warm snapshot (e.g., a shared Kotlin+Compose+plugins zygote in `~/.cache/mcj/nos/`, or a pre-built / prior-project snapshot matching the same Kotlin/JVM/plugin toolchain) rather than starting a cold JVM from scratch — ideally restoring that base snapshot to execute the real first build faster and saving the resulting project-warmed snapshot for subsequent builds (restore-then-checkpoint / layered reuse, or a shared warm base image).
3. **Preserve `--clean` / mutable-file safety (FR-20):**
   - Ensure the saved checkpoint holds zero open FDs or file-backed VMAs pointing into mutable project output/build directories (`R.jar`, `BuildConfig`, `ic-work`, `classes/`) so `--clean` and subsequent builds never fail on missing/mutated files.

**Acceptance criteria:**
- First build of `memories` with an empty `~/.cache/mcj/nos-proj/` compiles `app/src/main` only **once** (no throwaway scratch full compile), produces valid `.class` outputs and APK, and saves a reusable `~/.cache/mcj/nos-proj/<hash>/` snapshot in that same run.
- Subsequent builds (including after `--clean`) restore directly from the saved snapshot with zero re-warm.
- When a compatible shared/previous snapshot exists, even the first build of a new project/variant reuses it so first-build wall time is strictly faster than cold one-shot `MCJ_NOS=0` (and never ~2× slower).
