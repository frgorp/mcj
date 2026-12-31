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

## FR-24 (P0): Fix `rt_Collection_clear()` on `List.subList` Views (`mcj_rt_util.cpp:2204`)

**Current status:**
- `rt_List_subList()` (`src/native/runtime/mcj_rt_util.cpp:2379`) creates a live view (`sub->sub_root = list_root(l)`, `sub->sub_offset`, `sub->sub_size`) with an empty local `sub->items`.
- However, `rt_Collection_clear()` (`src/native/runtime/mcj_rt_util.cpp:2175-2206`, also called by `rt_AbstractList_clear()`) skips checking `l->sub_root && l->sub_size >= 0` and unconditionally executes `l->items.clear()` (L2204), making `list.subList(from, to).clear()` a silent no-op.
- **Real-world impact:** Breaks Chromium's `org.chromium.build.CustomD8` (`third_party/r8/java/src/org/chromium/build/CustomD8.java:49`: `args.subList(idx, idx + 2).clear()`), leaving `--desugar-dependencies` and `--file-tmp-prefix` in `argList` so `D8Command.parse()` rejects them with `Unknown option: --desugar-dependencies`. Replacing that single line with two `args.remove(idx)` calls makes AOT `CustomD8` pass with bit-for-bit identical `.dex` and `.desugardeps` output (~114 ms vs ~1.4 s JVM = **10–11.5× faster**).

**Acceptance criteria:**
- `rt_Collection_clear()` erases `[sub_offset, sub_offset + sub_size)` from `list_root(l)->items`, updates `sub_size = 0` and ancestor subList sizes / `mod_count` (preserving `ConcurrentModificationException` and unmodifiable-view checks), and passes a unit test covering nested `subList().clear()` + unmodified Chromium `CustomD8` with `--desugar-dependencies`.

---

## FR-25 (P0): Support `--lib <JAVA_HOME>` (`JdkClassFileProvider` / `jrt:/` or `jmods/*.jmod`) in `mcj aot` Runtime

**Current status:**
- Chromium's `dex.py:561` passes `--lib third_party/jdk/current` (a JDK 9+ directory containing `release` and `jmods/`) to `D8`/`CustomD8` on every desugared library target.
- Under `mcj aot`, R8's `com.android.tools.r8.JdkClassFileProvider.fromJdkHome()` -> `fromSystemModulesJdk()` crashes with:
  `java.lang.NoSuchMethodError: java/net/URLClassLoader.<init>([Ljava/net/URL;)V` (used by R8 to load `<JAVA_HOME>/lib/jrt-fs.jar` and open `FileSystems.newFileSystem(URI.create("jrt:/"), ...)`).
- Workaround currently requires pre-extracting `jmods/*.jmod` `classes/*.class` into a flat uncompressed JAR and rewriting `--lib <JAVA_HOME>` -> `--lib jdk23_java_modules.jar` (which works bit-for-bit identically at ~160 ms).

**Acceptance criteria:**
- Running AOT-compiled `D8` / `CustomD8` with `--lib <JDK_HOME>` (e.g. OpenJDK 17–23 with `lib/modules` + `jmods/`) succeeds natively with bit-for-bit DEX parity against HotSpot JVM — either by supporting `FileSystems.newFileSystem(URI("jrt:/"), ...)` / reading `lib/modules` or `jmods/*.jmod` in `libmcj_rt.a`, or by providing a runtime `JdkClassFileProvider` / `URLClassLoader`+`jrt` bridge.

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

## FR-27 (P1): `mcj-nos restore --cwd <dir>` Override & Atomic `.mcjidx` Cache Writes

**Current status:**
- **`mcj-nos` hardcodes checkpoint `cwd`:** `src/nos/blob.cpp:198` (`ok(raw(SYS_chdir, Word(h.cwd)), "chdir");`) always restores the working directory recorded at checkpoint time. Multi-`out/` build trees (e.g. Chromium `out/Debug`, `out/Release`, `out/AndroidBench`) must therefore maintain duplicate ~165–286 MiB zygote images per output directory instead of sharing one warmed image across build dirs.
- **Non-atomic `.mcjidx` writes:** `Classpath::save_index_cache()` (`src/classpath/classpath.cpp:159`) calls `write_file_bytes()` (`src/common/util.cpp:88`), which opens the final `.mcjidx` path directly with `std::fopen(path, "wb")`. Under parallel Ninja/Siso builds launching dozens of concurrent `mcj` invocations sharing `$MCJ_CACHE_DIR`, concurrent writers/readers can observe truncated/corrupt `.mcjidx` files.

**Acceptance criteria:**
- Add `mcj-nos restore <img_dir> --cwd <dir>` (or `--inherit-cwd`) so `blob.cpp` `chdir`s to the requested/caller working directory instead of `h.cwd` (verifying relative `@argfiles` and output paths work from any `out/<dir>` using a single shared zygote image).
- Update `Classpath::save_index_cache()` (or `write_file_bytes()` via an atomic helper) to write to `<cache_file>.tmp.<pid>.<tid>` in the same directory and publish via `rename()`, verified under a concurrent 16-process cold-cache stress test.

---

## FR-28 (P2): `libmcj_rt.a` JDK Stdlib Gaps Hit by Chromium `turbine.jar` & `trace_event_adder`

**Current status:**
- Chromium's `turbine.jar` (`com.google.turbine.main.Main`) AOT-compiles cleanly to a 16 MB ELF in 14.4 s (`1,205/3,735` classes), but immediately crashes in `Main.<clinit>` with `NoSuchMethodError: java/time/LocalDateTime.of(IIIIII)Ljava/time/LocalDateTime;`.
- Binary audit shows **43 unmodeled JDK stdlib signatures** in `turbine`, including core non-AP paths needed on every run: `java.time.LocalDateTime.of(IIIIII)`, `java.time.Duration.ofNanos(J)`, `java.util.jar.JarOutputStream.<init>`, `java.util.jar.JarEntry.<init>`, `java.util.LinkedHashMap.sequencedKeySet()` (JDK 21), `java.nio.file.FileSystems.{new,get}FileSystem(URI, ...)`, `Files.{newByteChannel,newDirectoryStream}`, and `Path.{resolve(Path),getFileSystem}`. *(Note: Turbine's `--processors`/`--processorpath` loads arbitrary annotation processors dynamically via `URLClassLoader`, which remains out-of-scope for closed-world AOT and is best served by `mcj-nos` — whereas non-AP header compilation targets are pure closed-world CLI invocations.)*
- Chromium's `trace_event_adder` (`build/android/bytecode/`) similarly hits `NoSuchMethodError: java/io/File.toURI()Ljava/net/URI;` (though it also relies on `URLClassLoader` for ASM `ClassWriter.getCommonSuperClass`), and `bundletool.jar` hits `NoSuchMethodError: java/text/BreakIterator.getLineInstance(Locale)`.

**Acceptance criteria:**
- Implement the missing pure-Java/NIO/Jar/Time stdlib entries (`LocalDateTime.of`, `Duration.ofNanos`, `JarOutputStream`/`JarEntry`, `LinkedHashMap.sequencedKeySet`, `File.toURI`, `Files.newByteChannel`/`newDirectoryStream`, `Path.resolve(Path)`, plus `jrt:/` from FR-25) so AOT-compiled `turbine.jar` runs non-AP header compilation (`--classpath android.jar --sources @files --javacopts --release 17 -- --output out.jar --gensrc_output gensrc.jar`) with SHA-256 parity against JDK 23.
