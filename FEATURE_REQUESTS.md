# Feature Requests for `mcj`

---

## FR-8 (P0): Native AOT `d8` / `r8` Execution (SDK-Tool Phase B in `libmcj_rt.a`)

**Current status (Phase B4 complete):**
- **`D8` runs 100% natively** (`Hello`, `gson` `0.80 s` vs `1.41 s` JVM = `1.76×` faster, bit-exact SHA-256, `core-1.13.1`, 20-JAR `memories`, `dexdump -d` OK).
- **`R8` runs natively & crash-free** (`32/32` STW O3 stress + `12/12` ASan+UBSan bit-exact) with `--mcj-gc-arena=4G` on `Hello` (`1.39 s` vs `2.05 s` JVM), `core-1.13.1`, `gson` (`5.58 s`), `mem20` (`17.73 s`), and `mem120` (`46.01 s`, `0.89 s` pause).
- **Remaining gap:** Full 154-JAR `memories` `R8` stays memory-bounded at **`6.82 GiB` RSS** (`<0.5×` JVM `13.57 GB`, 0 crashes) but still hits `timeout 420` — gated on Phase B5 compiler-side `vdisp` devirtualization/IC + `McjStackFrame` elision + runtime inline/trivial `McjObjArray` storage.

**Remaining acceptance criteria:**
- `r8 --release --min-api 26 ...` shrinks and dexes full 154-JAR `memories` end-to-end natively with `--no-java-fallback` cleanly within budget (faster than JVM `R8`) and passes `dexdump -f`.

---

## FR-26 (P1): Fix Multi-Threaded `--gc=stw` Race Crash & Reduce XL D8 `sys`/Locking Overhead

**Current status:**
- **Intermittent STW GC crash:** Under 64-thread AOT `CustomD8` (`--gc=stw --mcj-gc-arena=256M`) on 262-class `jsoup`, we observed a rare intermittent signal crash (1 failure during sweep; 0/66 on re-run, alongside `aborts=10` at `--mcj-gc-arena=100M` on XL `byte-buddy`), indicating a subtle multi-threaded STW suspend/mark/sweep race under high thread counts.
- **XL throughput bottleneck (`byte-buddy.jar`, 5,966 classes, 9 MB — ~4.5–5.0 GiB total alloc, ~50 MiB live):**
  - Stock JDK 23 `-XX:TieredStopAtLevel=1` completes in **3.64 s** (`937 MiB` RSS, `sys=3.08 s`, `30.5k` minor faults, `88k` voluntary ctx switches).
  - AOT `--gc=stw` takes **8.33 s** at `100M` (`608 MiB`, 58 cycles, `pause=1.30 s`, `dtor=2.94 s`, `sys=15.36 s`, `80k` minflt, `166k` vol_cs) and **5.92 s** at `4G` (`5,832 MiB`, 1 cycle, `dtor=1.27 s`, `sys=21.73 s`, `442k` minflt); disabling GC (`arena=4G MCJ_GC_THRESHOLD_MB=0`) still takes **5.20 s** (`sys=24.31 s`, `501k` minflt).
  - Two distinct root causes in `mcj_rt_core.cpp`:
    1. `gc_map_arena_locked()` (`mcj_rt_core.cpp:840`) uses plain `MAP_PRIVATE | MAP_ANONYMOUS` without `MADV_HUGEPAGE` (or optional eager/THP pre-faulting), causing `442k–501k` 4 KiB minor faults (`+9–10 s` `sys` at `4G`).
    2. Even at `100M` (`80k` faults), `sys` is `13.3–15.4 s` and `vol_cs=166k` due to 64-thread contention on `GcGlobal::heap_mu` slab carving plus C++ `std::vector`/`std::unordered_map` `malloc`/`free` churn and destructor sweeps (`dtor_ms=1.3–2.9 s`).

**Acceptance criteria:**
- Reproduce and eliminate the multi-threaded `--gc=stw` signal crash under high-concurrency D8 stress (`100/100` clean runs on `jsoup` and `byte-buddy` with `--mcj-gc-arena=100M..512M` and ASan/TSan checks).
- Add `madvise(..., MADV_HUGEPAGE)` (or a tunable `--mcj-gc-hugepages` / pre-fault option) to `gc_map_arena_locked()` and reduce `GcGlobal::heap_mu` + C++ collection heap churn so XL 5,966-class D8 matches or beats JDK 23 `-XX:TieredStopAtLevel=1` (`<= 3.6 s`) at `< 1.5 GiB` RSS.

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

## FR-30 (P1): Fix Builtin `java.util` Collection/Map Superclass Chains (`AbstractCollection`/`AbstractList`/`AbstractSet`/`AbstractQueue`/`AbstractMap`) for SDK 36+ `d8.jar`

**Context / repro:**
- AOT-compiling Android SDK `build-tools/36.0.0/lib/d8.jar` (`R8_8.10.9-dev`) with `mcj aot d8.jar --main com.android.tools.r8.D8 --gc=stw -O2` succeeds (`39.1 s`, `72 MB` ELF), but fails immediately at runtime with:
  ```
  Caused by: java.lang.ClassCastException: class java.util.ArrayList cannot be cast to class java.util.AbstractCollection
      at com.android.tools.r8.utils.i.<init>(R8_8.10.9-dev:9)
  ```
- **Root cause:** In `src/native/runtime/mcj_rt_core.cpp` (lines `2903–3097`) and `src/native/runtime/mcj_rt_builtins.def`, standard JDK abstract base classes and their concrete subclasses declare `java/lang/Object` as their superclass instead of the real JDK hierarchy:
  - `AbstractList`, `AbstractSet`, `AbstractQueue` → should extend `AbstractCollection` (not `Object`).
  - `ArrayList`, `Vector` → should extend `AbstractList`; `LinkedList` → `AbstractSequentialList`; `ArrayDeque` → `AbstractCollection`; `PriorityQueue` → `AbstractQueue`; `HashSet`/`TreeSet`/`EnumSet` → `AbstractSet`; `HashMap`/`TreeMap`/`IdentityHashMap`/`WeakHashMap`/`EnumMap`/`ConcurrentHashMap` → `AbstractMap`.
- Newer R8 builds (`8.10+`, shipped in Android SDK `build-tools/36.0.0+`) shrink/narrow `Collection` types to `AbstractCollection` (and similar abstract superclasses), triggering `checkcast` failures at runtime.

**Acceptance criteria:**
- Wire the standard JDK superclass chains for `java.util` collections/maps in both `mcj_rt_core.cpp` (`MCJ_DEFINE_CLASS_INFO`) and `mcj_rt_builtins.def` (`MCJ_BUILTIN_CLASS`), ensuring `instanceof` / `checkcast` and virtual dispatch behave identically to the JDK.
- Add a runtime regression test verifying `instanceof` and casts (`ArrayList` → `AbstractList` → `AbstractCollection`, `LinkedList` → `AbstractSequentialList`, `HashSet`/`TreeSet` → `AbstractSet` → `AbstractCollection`, `HashMap`/`TreeMap` → `AbstractMap`, `ArrayDeque` → `AbstractCollection`, `PriorityQueue` → `AbstractQueue` → `AbstractCollection`).
- AOT-compiled `build-tools/36.0.0/lib/d8.jar` runs end-to-end on `--lib <JDK_HOME>` and Android JARs without `ClassCastException` and passes `dexdump -f`.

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

## FR-32 (P0): Implement Java 9 Range Overloads of `java.util.Arrays.equals` (and `compare` / `mismatch`) in `libmcj_rt.a`

**Current status:**
- `src/native/runtime/mcj_rt_builtins.def:1130-1138` only binds the 2-argument `Arrays.equals(a, b)` overloads and lacks all Java 9 6-argument slice overloads (`Arrays.equals(a, aFromIndex, aToIndex, b, bFromIndex, bToIndex)`). Similarly, `Arrays.mismatch` only binds range overloads for `B`/`I`/`J`/`Obj` (L2584-2587, missing `Z`/`C`/`S`/`F`/`D`) and `Arrays.compare` / `compareUnsigned` lack 6-argument range overloads.
- **Real-world impact:** During a full clean 4,715-step Chromium `chrome_public_apk` build using AOT-compiled `CustomD8` (`custom_d8_upstream_stw`), `//third_party/kotlin_stdlib:kotlin_stdlib_java__dex` crashed with:
  ```
  java.lang.NoSuchMethodError: java/util/Arrays.equals([BII[BII)Z
      at com.android.tools.r8.ir.desugar.LambdaDescriptor.delegatesToKotlinLambdaImplMethod(...)
  ```
  (triggered whenever D8 desugars Kotlin lambdas).

**Acceptance criteria:**
- Implement all Java 9 6-argument range overloads of `java.util.Arrays.equals` (`[Z`, `[B`, `[C`, `[S`, `[I`, `[J`, `[F`, `[D`, `[Ljava/lang/Object;`, plus `Comparator` overload) — and complete the matching range overloads for `Arrays.mismatch`, `Arrays.compare`, and `Arrays.compareUnsigned` — with exact JDK null / `IllegalArgumentException` (`from > to`) / `ArrayIndexOutOfBoundsException` checks.
- Add a unit test covering all primitive + object range overloads and verify AOT `CustomD8` dexes `kotlin-stdlib` cleanly end-to-end with `dexdump -f` parity.

---

## FR-33 (P2): Optimize Large-APK (~300 MB) `apksigner` AOT Throughput (`MessageDigest` / Chunked I/O)

**Current status:**
- On small and medium APKs, AOT-compiled `apksigner.jar` (`--gc=none`) crushes JDK 23: **21.3 ms** vs `473.1 ms` (**22.2× faster**) on a 50 KB APK and **82.9 ms** vs `688.6 ms` (**8.3× faster**) on a 20 MB APK, with bit-for-bit identical v2+v4 output.
- However, on a full standalone ~300 MB Chromium `ChromePublic.apk` (`incremental_install=false`, v2 + v4 `.idsig` signing), `apksigner[aot]` took **2.00 s** (making `apkbuilder+apksigner` **5.46 s** vs **4.53 s** on stock JDK 23 — ~0.93 s slower than HotSpot).
- `src/native/runtime/mcj_rt_security.cpp:900-950` already delegates `MessageDigest.update` to OpenSSL `EVP_DigestUpdate`, so the ~300 MB throughput gap likely stems from large-file I/O / `FileChannel` / `ByteBuffer` / `RandomAccessFile` copying in `mcj_rt_io.cpp`, `apksig` v2/v4 1 MiB chunk-hashing worker/dispatch overhead, or OpenSSL SHA-256 vs. HotSpot SHA-NI intrinsic efficiency on large buffers.

**Acceptance criteria:**
- Profile AOT `apksigner sign` (v2 + v4) on a 300 MB APK against OpenJDK 23 to pinpoint whether time goes to `MessageDigest` hashing, `FileChannel`/`ByteBuffer` I/O copies, or AOT dispatch/allocation in `apksig` loops.
- Close the throughput gap so AOT `apksigner` matches or beats JDK 23 on ~300 MB APKs (while preserving bit-for-bit identical APK and `.idsig` output).
