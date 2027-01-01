# Feature Requests for `mcj`

---

## FR-8 (P0): Native AOT `d8` / `r8` Execution (SDK-Tool Phase B in `libmcj_rt.a`)

**Current status (Phase B5 + B6-A + B6-B complete):**
- **`D8` runs 100% natively** (`Hello`, `gson` **`0.34 s`** vs `1.53 s` JVM 17 = **`4.5×` faster**, bit-exact SHA-256; XL `byte-buddy` `3.62 s` @ `969 MiB` RSS at `512M` / `3.21 s` at `4G`; `core-1.13.1`, 20-JAR `memories`, `dexdump -d` OK).
- **`R8` runs 100% natively end-to-end**, including full 154-JAR `memories` (`--mcj-gc-arena=4G`, `--aot-opt=all`): improved from `399.27 s` pre-B5 → `154.42 s` → **`121.32 s`** on `b87665b` (**`409.9 s` user CPU = `−37.5%` less than JVM 17 `656.2 s`**, `vol_cs` `773k → 266k`, `dtor` `15.2 → 5.89 s`, `dexdump -f` OK `11,174 cls / 53,869 mth` bit-exact across runs), and **`125.74 → 118.70 s`** calm (`−7.04 s`, `435.8 → 412.1 s` user, `6/6` bit-exact SHA-256) with `328b4ad` (`dynamic_cast` relocations `146 → 5`, Itanium offset-0 `obj_vptr` fast paths, `ChmShard` 2-cache-line layout, seqlock `slots`/`cap` direct loads, `String` hash/equals fast path, unsynchronized lock skip, `newSetFromMap(IHM).add` `3.94×`). Beats JVM 17 wall-clock on `Hello` (`0.81 s` vs `1.93 s`), `gson` (`2.06 s` vs `5.14 s`), and `mem20` (`6.30 s` vs `10.11 s`), with `mem120` at `18.89 s`.
- **Remaining gap:** Close the remaining multi-core wall-clock gap on full 154-JAR `memories` vs quiet JVM 17 (`118.7 s` vs `70–72 s` wall, despite `−37%` lower total user CPU).

**Remaining acceptance criteria:**
- `r8 --release --min-api 26 ...` shrinks and dexes full 154-JAR `memories` end-to-end natively with `--no-java-fallback` faster than JVM `R8` (`< 70 s` wall) and passes `dexdump -f`.

---

## FR-26 (P1): Fix Multi-Threaded `--gc=stw` Race Crash & Reduce XL D8 `sys`/Locking Overhead

**Current status (Phase B5-B + B6-B + STW/OpenSSL/FR-41/FR-44 fixes landed; throughput target met, soak fix in progress):**
- **STW GC & exit-race hardening landed:** Fixed `visit_conservative` arena-gap UAF (`ae6791a`), `TreeMap`/`TreeSet` `Iterator.remove` infinite loop & libstdc++ `emplace_hint` UAF (`de0ac10`), monitor/`Thread.join`/`Arrays.sort`/`ZipFile`/`Map` `McjGcKeep` roots (`8d23e37`), and OpenSSL 3 `atexit()` worker-thread race (`fb282e2`, `OPENSSL_INIT_NO_ATEXIT`). Verified with `100/100` `d8gson`, `100/100` `jsoup` (`50× 100M` + `50× 256M`), `30/30` `mem154`, and `35.8M`-op 12-thread poisoned STW GC stress.
- **XL throughput (`byte-buddy.jar`, 5,966 classes, 9 MB — ~4.5–5.0 GiB total alloc, ~50 MiB live):**
  - Landed 2 MiB-aligned arenas without `MADV_HUGEPAGE`, 4-tier inline-tail `McjArrayStorage`, flat GC-managed `McjMapImpl`, `McjListVec`, thin-lock CAS monitors, waiter-gated `ConcurrentKeyGuard`, seqlock `IdentityHashMap`, 16-stripe sharded `CHM`, `McjObj` `24 B` header, and `pending_dtors` trimming.
  - **`512M` now beats the `<= 3.6 s` @ `< 1.5 GiB` target under BOTH modes** vs. JDK 23 `-XX:TieredStopAtLevel=1` (`3.65 s`, `958 MiB`):
    - `--aot-opt=default`: `4.02 s` → **`3.28 s`** (`1,217 MiB` RSS, `vol_cs` `6.3k`, `dtor` `259 ms`).
    - `--aot-opt=all`: `3.62 s` → **`2.79 s`** (`1,241 MiB` RSS, `vol_cs` `83k → 6.9k`, `dtor` `970 → 274 ms`).
- **Remaining gap:** `100/100` `jsoup` passed cleanly, while the `byte-buddy` `128M` soak caught a `2/150` `SIGSEGV` + `2` TSan data races currently being fixed before closing FR-26.

**Acceptance criteria:**
- Confirm `100/100` clean runs on `jsoup` and `byte-buddy` with `--mcj-gc-arena=100M..512M` and ASan/TSan checks.
- Match or beat JDK 23 `-XX:TieredStopAtLevel=1` (`<= 3.6 s`) at `< 1.5 GiB` RSS on XL 5,966-class D8 (including under default `--aot-opt`).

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

**Current status (`8f0e0e0` + `a1039dd` + `ac6257d` + `cb88c5b` + `bf16b3c` landed; `turbine.jar` and `javac` run bit-exact, `manifest-merger.jar` cleared all native refusals):**
- On-demand `--jdk-home <JAVA_HOME>` `.jmod` pure-Java loading (`java.{base,compiler,xml,...}.jmod`), `URLClassLoader.getResourceAsStream`/`getResource` JAR lookup (unblocking bytecode-inspection tools like `trace_event_adder`), and the `use_baked_jars` tree-shaking guard have landed (`8f0e0e0`).
- Combined with `ByteArrayInputStream`/`ByteArrayOutputStream` protected fields (`b6642ad`, `af27ba1`) and `Runtime.version()`/`Runtime$Version` + `List extends SequencedCollection` (`a1039dd`, `ac6257d`), AOT-compiled Chromium **`turbine.jar` runs end-to-end with bit-exact SHA-256 parity** against OpenJDK 23 in both non-AP mode and scoped `--open-pkg` AP mode on `--release 17` fixtures.
- **Remaining gap:**
  - **`manifest-merger.jar`**: FR-47 Stage 1 + Stage 2 (`Unsafe` + `Reflection`, `bf16b3c`) dropped reachable native refusals from `56` (20 classes) → **`0` native refusals** (`--emit-llvm` exits `0`). Remaining step: link and run a 2-manifest merge parity check vs. OpenJDK 23.
  - **`javac` (`jdk.compiler.jmod`)**: **Resolved in FR-47 Stage 1 & Stage 2** — plain OpenJDK 23 `javac` (`com.sun.tools.javac.Main`) and `javac` + `ErrorProne` + `NullAway` now AOT-compile via `--jdk-home` with 0 native refusals and bit-exact `.class` parity (including `--release 17` via `ct.sym`).

**Remaining acceptance criteria:**
- Implement or stub the remaining native JDK methods required for `manifest-merger.jar` so AOT-compiled `manifest-merger.jar` runs cleanly with semantically identical output vs. OpenJDK 23.
- Document or resolve the remaining native gaps for `jdk.compiler.jmod` `javac`.

---

## FR-41 (P1): Optimize AOT `CustomD8` Throughput on ~1,000-JAR `final_dex` Merges (`chrome_public_apk.mergeddex.jar`)

**Current status (`290c8c1` landed `−4.6 s` / `−17.1%` on `final_dex`, narrowing the gap vs. JDK 23 to `~3.6 s`):**
- FR-39 (`214da27`, `3833332`) eliminated the `McjMonitor`/`McjExecutorObj` futex convoy and `mmap`-backed `ZipFile`, making AOT `CustomD8` (`--gc=stw --aot-opt=all`) beat OpenJDK 23 `-XX:TieredStopAtLevel=1` on single-archive multi-thousand-entry merges (`chrome_java.dex.jar`: 1 JAR, `3,707` `.dex` entries -> `3.35 s` median / `3.20 s` best vs `3.70 s` JDK 23, `−47%` user CPU, `17.7×` fewer vol_cs).
- Profiling Chromium's `chrome_public_apk__final_dex` (`1,033` `.dex.jar` archives, `39,007` `STORED` entries -> `10` `classes*.dex`, `10/10` bit-exact SHA-256 parity) ruled out `ZipFile` `mmap`/`madvise` (`0.014 s` total) and landed (`290c8c1`): O(log N) sorted `GcLargeRange` lookup, exact leaf/`mcj_trace` skip, lazy ascending partial-slab free-list rebuild, `mcjc_new_obj_{32..128}`, pure-pointer `mcj_identity_hash_ptr`, lock-free `IdentityHashMap` pre-checks, single-word `McjExecutorObj` futexes, cached string literals + concrete self-`<clinit>` elision, removing `MADV_HUGEPAGE`, and glibc `mallopt(M_TOP_PAD, 64 MiB)` (`mprotect` `120,522 -> 50`):
  - **`final_dex` (`512M` arena):** `26.93 s ->` **`22.33 s`** median (`21.27 s` best, **`−4.60 s` / `−17.1%`**), GC pause `2,531 -> 1,127 ms` (`2.2×`), sweep `399 -> 104 ms` (`3.8×`), `vol_cs` `277k -> 171k`.
  - **`final_dex` (`4G` arena):** `27.06 s ->` **`21.97 s`** median (`−4.62 s` / `−17.4%`), GC pause `2,209 -> 665 ms` (`3.3×`), sweep `411 -> 83 ms` (`5.0×`), `user` CPU **`57.6 s`** vs **`77.7 s`** JDK 23 (`−26%` lower CPU).
  - **`chrome_java.dex.jar` (`512M`):** improved `3.77 -> 3.35 s` (`290c8c1`) and **`2.97 s`** median / `2.75 s` best (`084f65a`) vs `3.95 s` JDK 23 (**`1.33×`**), beating both baseline and JDK 23 across all rounds.
- Follow-up (`084f65a`) added closed-world no-op `<clinit>`, expanded `nothrow-frame` (`579 -> 5,040`), outlined cold `vdisp` slow paths (`builtin_caches` `98 -> 219`), a bounded `mincore`+`MADV_DONTNEED` `GcLargeObj` cache (`final_dex` `512M` `sys` `−1.88 s`, `minflt` `598k -> 465k`, `live_MB` `−95 MB`), and `McjString::j_compareTo` SWAR, while FR-44 Waves B–C (`afc31a4`, `5add357`) eliminated `OrderedData` C++ heap churn for `LinkedHashMap`/`TreeMap`.
- Header shrink & large-cache scaling (`b016984`) plus Wave D inline `McjString` (`0bde6b4`, `5752316`): shrunk `McjObj` `32 -> 24 B` (packing 4-bit `McjGcBits` into low 4 bits of `monitor_bits` with `alignas(16) McjMonitor`, dropping `identity_hash`, skipping `fetch_and` in `~McjObj` when uninflated), added `24/40/56 B` slab classes (keeping `kArrTailOff = 64` 16-byte aligned), scaled `GcLargeObj` cache caps (`min(256 MiB, arena/4)` total, `min(64 MiB, arena/8)` obj, 4,096-page chunked `mincore`), flushed `large_cache` before STW/OOM, and shrank `McjString` `64 -> 40 B` with inline GC-slab storage. Combined with Wave C (`5add357`), calm `final_dex` closed to **`+1.00 s`** behind JDK 23 (`24.30` vs `23.30 s`, `54.7` vs `80.9 s` user CPU), `chrome_java` reached **`2.82 s`** vs `3.92 s` JDK 23 (**`1.39×`**), and Wave D (`26e03fd`) further cut `final_dex 512M` RSS by **`−283 MiB`** (`10a -> 9a`) and `dtor_ms` by **`−20.5%`**.
- **Remaining gap:** close the remaining wall-clock gap on `final_dex` vs. JDK 23 (lazy cold-path `McjStackFrame` pushes on hot non-leaf array methods and remaining multi-threaded contention/throughput hotspots).

**Remaining acceptance criteria:**
- Close the remaining `~3.6 s` gap so AOT `CustomD8` matches or beats Stock JDK 23 (`<= 17.8–18.3 s` on `chrome_public_apk__final_dex`, target `<= 12 s`), enabling 100% AOT `CustomD8` across all `1,036` Chromium DEX targets without needing an `aot_d8_max_inputs` fallback threshold.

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
- **Progress landed (`01dac67`, `afc31a4`, `084f65a`, `5add357`, `b016984`, `0bde6b4`, `5752316`):**
  - **Codegen & GC (`084f65a`, `b016984`):** closed-world no-op `<clinit>`, expanded `nothrow-frame` (`579 -> 5,040`, `8.7×`), outlined cold `vdisp` slow paths (`builtin_caches` `98 -> 219`), scaled `GcLargeObj` cache (`min(256 MiB, arena/4)` total, `min(64 MiB, arena/8)` obj, 4,096-page chunked `mincore`, pre-STW/OOM flush), `McjString::j_compareTo` SWAR, and `McjObj` `32 -> 24 B` header shrink (`monitor_bits` 4-bit tag packing + `24/40/56 B` slab classes). Cuts `10.2k`-class single-JAR `CustomD8` allocation `−9.2%..−9.5%` (`−2.58..−2.63 GB`), winning 3/3 rounds at `1G` (`11.54 -> 11.14 s`) and `2G` (`10.46 -> 10.05 s`, `512M` `12.44 s`), and `chrome_java` `3.42 -> 3.17 s` vs `4.48 s` JDK 23 (`1.41×`).
  - **Runtime heap-churn elimination (`01dac67`, `afc31a4`, `5add357`, `0bde6b4`, `5752316`):** `rt_DOS_writeUTF` stack buffer/BAOS fast path, `McjString`/`StringBuilder` SWAR + cached-hash fast reject, flat GC-managed `LinkedHashMap` (`MapMode::LINKED`), compact GC-managed small `TreeMap`/`EnumSet` (`<= 64` sorted KV array + trimmed `TreeData`, removing `OrderedData` / `std::list` / unused `std::unordered_map`), and **Wave D inline `McjString`** (`64 -> 40 B` `McjStringStorage` replacing `std::u16string`, preserving GC-leaf fast path & atomic `acquire`/`release` `hashCode` bit, tiered inline GC-slab `<= 4076` dtor-free / `malloc` `4077..32768` / inline `GcLargeObj` `> 32768`, zero-copy fast-path unpinned-source GC snapshot guard for `mcj_str_from_{mutf8,utf8,utf16}`). On a 5k-file synthetic `turbine_stw` bundle, C++ `operator new` calls dropped a further **`−73.1%`** (`1.88M -> 506k`, **`−93.3%` / `14.9×` fewer cumulative** vs pre-Wave-A `7.55M`), GC `dtor_ms` dropped **`−76.1%..−78.4%`** (`4.2–4.6×` faster), and wall improved on `5k 1G` (`10.28 -> 8.51 s`) and `10k 1G` (`14.87 -> 12.91 s`, `−148 MiB` RSS, `−1` arena).
- **Remaining gap:** `McjStringBuilder` heap spill (`~210k` of the remaining `506k` `operator new`s on 5k `turbine_stw`) and lazy cold-path `McjStackFrame` pushes to close the remaining gap vs. JDK 23 on `10k+` `CustomD8` and `5k+` `turbine_stw`.

**Remaining acceptance criteria:**
- Profile AOT `CustomD8` (`10k–39k` single-JAR classes) and AOT `turbine_stw` (`5k–12k` `.java` files) with `MCJ_GC_STATS=1` and `perf` against OpenJDK 23 to separate STW GC pause time from hot-loop codegen/runtime overhead.
- Close the large-input gap so AOT `CustomD8` matches or beats Stock JDK 23 at `10k+` classes (`<= 12.9 s`) and AOT `turbine_stw` / `McjNosTurbineWorker` matches or beats Stock JDK 23 at `5k+` `.java` files (`<= 3.9 s`).

---

## FR-47 (P1): Closed-World AOT-Sealing of `javac` + Static Plugin/AP Registration (`ErrorProne` + `NullAway` + Fixed APs) & `--exec` Pool Worker

**Current status / motivation:**
- Today, Chromium's `javac` (`830` steps) and `ErrorProne` + `NullAway` static analysis run on JVM workers (`mcj-nos` / `mcj-nos pool`). Cold Stock `javac + ErrorProne + NullAway` takes **`~2.7 s`** per target vs. **`~204 ms`** warm, and JVM snapshots still carry higher RSS and OS-update checkpoint sensitivity (though FR-45 mitigated `locale-archive`).
- Crucially, Chromium's `javac` plugins and annotation processors are a **fixed, closed set of checked-in JARs** — not arbitrary runtime plugins:
  - **Error Prone + NullAway + Chromium checkers** (`build/android/gyp/errorprone.py` & `compile_java.py`):
    - `third_party/android_build_tools/error_prone/cipd/error_prone_core.jar` (`15.5 MB`, `META-INF/services/com.sun.source.util.Plugin`: `com.google.errorprone.ErrorProneJavacPlugin`)
    - `third_party/android_build_tools/nullaway/cipd/nullaway.jar` (`5.7 MB`, `META-INF/services/com.google.errorprone.bugpatterns.BugChecker`: `com.uber.nullaway.NullAway`, `RequireExplicitNullMarking`)
    - `errorprone_plugin.javac.jar` (`0.06 MB`, `12` Chromium `BugChecker`s + `META-INF/services/com.uber.nullaway.LibraryModels`: `ChromeNullAwayLibraryModel`)
    - Invoked with `-processorpath <jars>`, `-XDcompilePolicy=simple`, `'-Xplugin:ErrorProne -XepOpt:NullAway:OnlyNullMarked -XepOpt:NullAway:JSpecifyMode=true -XepAllErrorsAsWarnings -Xep:<check>:OFF|WARN ...'`, and `-J--add-exports=jdk.compiler/com.sun.tools.javac.{api,file,main,model,parser,processing,tree,util}=ALL-UNNAMED` + `-J--add-opens=jdk.compiler/com.sun.tools.javac.{code,comp}=ALL-UNNAMED`.
  - **Annotation processors (`6/830` targets in `chrome_public_apk`, incl. `chrome_java`):** fixed checked-in processors such as `org.chromium.components.module_installer.builder.ModuleInterfaceProcessor` (and Dagger/AutoService in other targets) invoked via `-processor` / `-processorpath`.
- Closed-world AOT-sealing of `jdk.compiler` (`javac`) together with those fixed plugin/AP JARs avoids open-world runtime `URLClassLoader` DSO compilation, unlocks full `--aot-opt=all` devirtualization across `javac` + `ErrorProne` + `NullAway`, eliminates JPMS `--add-exports`/`--add-opens` friction, and pairs directly with `mcj-nos pool --exec` (following FR-42's `McjNosTurbineWorker` pattern: zero JVM, zero checkpoint files, flat `~150–200 MiB` RSS, instant cold start).
- **Progress landed (FR-47a + Stages 1–3):**
  - **Closed-world plugin/service sealing (`2196797`, `d71b549`):** `--seal-plugins <jar>` scans `META-INF/services/*`, roots providers into a static `ServiceLoader` registry (including `ServiceLoader.stream()`/`Provider` and `ClassLoader.getPlatformClassLoader()`), adds `java.lang.reflect.Parameter`, and ships built-in `jdk.compiler` `provides` pairs.
  - **Stage 1 — plain OpenJDK 23 `javac` native AOT (`cb88c5b`):** Minimal closed-world JDK stubs (`mcj_rt_jdk_stubs.cpp`: `Module`, `ResourceBundle`/`ListResourceBundle`/`PropertyResourceBundle`, `ModuleFinder`, `TimeZone`, `InetAddress`, `AbstractQueue`, collection/stream/locale helpers) + flat ZIP `FileSystem` (`ct.sym`) and `Files.walkFileTree` in `mcj_rt_io.cpp`. Plain OpenJDK 23 `com.sun.tools.javac.Main` compiles via `--jdk-home` with **0 native refusals** (`1,770` classes, `25 MB` ELF, `capped=0`), producing bit-exact `.class` SHA-256 parity on `CoreTest`, `OopAndLambdaTest`, and `CoreTest --release 17` (`ct.sym`), with cold `-O1` median **`66.6 ms`** vs **`728.0 ms`** JDK 23 (**`10.9×`**) and `--release 17` **`100.8 ms`** vs **`761.5 ms`** (**`7.6×`**).
  - **Stage 2 — closed-world AOT `javac` + `ErrorProne` + `NullAway` + plugin JARs (`bf16b3c`):** Added `mcj_rt_unsafe.cpp` (`Unsafe`, `VarHandle`, `Reflection`, `TypeVariable`, `JarFile`, `ToolProvider`, `LockSupport`, `ThreadLocalRandom`, `StackWalker`, `FilePermission`, `cls_id`s `620..634`), `FileSystemProvider` + `FileSystem.provider()` (unblocking uncached `-cp`/`-processorpath` JARs), inheritable `MCJ_BASE_*` `21..24` (`MapEntry`, `ThreadLocal`, `AtomicReference`, `ReentrantLock`), `@PolymorphicSignature` erasure, and gated `Class.getTypeParameters` signature metadata. Sealing `javac` + `error_prone_core.jar` + `nullaway.jar` + `errorprone_plugin.javac.jar` (all `640` `BugChecker`s) AOT-compiles with **0 native refusals** and **0 forbidden-API refusals** (`8,150` classes, `119 MB` ELF, `capped=0`), with cold `-O1` median **`147.0 ms`** vs `1,643.8 ms` JDK 23 (**`11.18×`**) on `Clean.java` (bit-exact `.class` SHA-256) and **`161.9 ms`** vs `1,744.8 ms` (**`10.78×`**) on `Buggy.java` (byte-for-byte identical `[SelfEquals]` + `[NullAway]` diagnostics), refusing unsealed `-processorpath` plugin JARs (`rc=1`), verified by `tests/aot_jmods/javac_errorprone_smoke.sh`.
  - **Stage 3 — resident framed AOT `javac` worker (`4b31cea`):** `runner/McjNosToolWorker.java` AOT-compiles natively via `--jdk-home` with `--aot --warm-jdk --cache-jars` (`1,798` classes, `25 MiB` ELF, zero JVM, zero checkpoint files, `mcj-nos pool --exec`), bounded in-RAM JAR LRU (`0` idle `.jar`/`ct.sym` FDs, flat `~181–192 MiB` RSS / `199 MiB` peak vs `324 MiB` warm JVM), 100% `.class` SHA-256 and exact negative-stderr parity across default and `--release 17`, verified by `tests/nos/test_javac_aot_pool.sh` (warm AOT pool median **`36 ms`** on `CoreTest` vs `90 ms` stateless AOT / `600 ms` cold JDK 23, and **`58 ms`** vs `665 ms` on 21-file Chromium `build/annotations`).
- **Remaining gap:** Integrate sealed Stage 2 `ErrorProne` + `NullAway` (+ `ModuleInterfaceProcessor` once built locally) directly into the resident Stage 3 `--exec` pool worker and verify end-to-end on Chromium targets.
- *(Dependencies: benefits from **FR-44**'s large-input AOT scaling before replacing HotSpot C2 on 1,804-file `chrome_java` clean compiles — whereas Error Prone/NullAway and Chromium's `724/829` tiny `<=10`-file / `1f`/`10f` partial compiles win immediately.)*

**Acceptance criteria:**
- **Closed-world `javac` + plugin/AP sealing:** Compile `jdk.compiler` (`com.sun.tools.javac.Main` / `javax.tools.ToolProvider.getSystemJavaCompiler()`) plus explicit sealed plugin/AP JARs at AOT compile time (e.g., `--seal-plugins` / `--bake-services` scanning and rooting `META-INF/services/com.sun.source.util.Plugin`, `javax.annotation.processing.Processor`, `com.google.errorprone.bugpatterns.BugChecker`, `com.uber.nullaway.LibraryModels`, etc., into a static compile-time registry, ignoring `-J--add-exports`/`-J--add-opens` cleanly).
- **Static `ServiceLoader` / `ClassLoader` resolution:** Intercept `ServiceLoader.load(...)`, `ClassLoader.getPlatformClassLoader()`, and `URLClassLoader` lookups for `-Xplugin:` and `-processor` / `-processorpath` so sealed plugins/APs resolve directly from the AOT binary without dynamic bytecode loading, emitting a clear diagnostic/non-zero exit if an unsealed runtime plugin/AP is requested.
- **Resident `mcj-nos pool --exec` worker:** Provide a persistent framed AOT `javac` (+ sealed Error Prone/NullAway/AP) worker (following FR-42's `McjNosTurbineWorker` pattern: bounded `(fileKey, mtime_ns, size)` in-RAM JAR cache + pre-warmed `ct.sym` / `jmods`, `~150–200 MiB` flat RSS, `0` idle JAR FDs) achieving 100% `.class` SHA-256 and diagnostic parity vs. OpenJDK 23 on Chromium `javac`, `ErrorProne + NullAway`, and `ModuleInterfaceProcessor` targets.
- **Stretch (native zero-JVM FR-43):** Support sealing `javac` + `CustomD8` together into a single `--exec` AOT binary with zero-copy in-RAM `.class -> .dex` handoff (native zero-JVM equivalent of `McjNosMultiWorker` / `PoolFusedRunner`).
