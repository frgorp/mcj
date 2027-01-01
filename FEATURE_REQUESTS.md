# Feature Requests for `mcj`

---

## FR-8 (P0): Native AOT `d8` / `r8` Execution (SDK-Tool Phase B in `libmcj_rt.a`)

**Current status (Phase B5 + B6-A + B6-B complete):**
- **`D8` runs 100% natively** (`Hello`, `gson` **`0.34 s`** vs `1.53 s` JVM 17 = **`4.5×` faster**, bit-exact SHA-256; XL `byte-buddy` `3.62 s` @ `969 MiB` RSS at `512M` / `3.21 s` at `4G`; `core-1.13.1`, 20-JAR `memories`, `dexdump -d` OK; `chrome_java` **`2.36 s`** vs `4.01 s` JDK 23 = **`1.70×`**, `1,033`-JAR `final_dex` `4G` **`18.48 s`** [best `18.47 s`, `RSS 5.84 GiB` `−10.9%`] vs `20.27 s` JDK 23 = **`1.10×`**, `10/10` bit-exact; `10.2k`-class `real_10k` `2G` **`7.22 s`** [best `7.18 s`, `RSS 2.80 GiB` `−24.8%`] vs `8.73 s` JDK 23 = **`1.21×`**; standalone `turbine 5k 1G` **`5.98 s`** [best `5.88 s`, `RSS 2.38 GiB` `−15.5%`] — FR-41 & FR-44 closed).
- **`R8` runs 100% natively end-to-end**, including full 154-JAR `memories` (`--mcj-gc-arena=4G..8G`, `--aot-opt=all`): improved from `399.27 s` pre-B5 → `154.42 s` → **`121.32 s`** (`b87665b`) → **`112.18 s`** (`5f42a0c`) → **`84.68 s`** (`bafb7e6`) → **`83.10 s`** (`b0785a2` `4G`, `RSS 7.27 GiB` `−30.1%`, `2` arenas) → **`81.36 s`** mean at `8G` (best **`81.30 s`**) on `dfbf6f9` (**`−47.3%`** vs `154.42 s` ref; vs JDK 17 `72.79 s` mean / `69.80 s` quiet = **`+8.57..+11.56 s`**), with **`26` cycles**, pause **`2.35 s`**, `2` arenas, `RSS 10.71 GiB`, user CPU **`255.4 s`** (**`−60.7%`** vs JDK 17 `649.8–737.7 s`; `4G`: `83.33 s` at **`7.14 GiB`** RSS, `49–50` cycles, `4.47 s` pause, `−59.8%` user), `dtor 0.99 s`, and `dexdump -c/-d` PASS + `dexdump -f` 100% identical across all 6 tables (`39,745` str / `12,866` type / `13,168` proto / `40,909` field / `53,869` mth / `11,174` cls; `3/3` deterministic AOT SHA-256). Phase timing (`printtimes=1`) showed AOT beats JDK 17 on `Read app`, `LIR->IR->DEX`, and `Lens rewrite`, while `Enqueuer > Grow the tree.` (`1.48×`/`1.94×`), `Remove dead code` (`1.78×`/`2.66×`), and `Inlining` (`1.74×`/`2.06×`) hold the remaining gap. Key wins stacked through `dfbf6f9`: `dynamic_cast` elimination + Itanium offset-0 `obj_vptr` fast paths (`328b4ad`), futex-parked mark workers + parallel arena-indexed STW sweep + 64-bin `large_cache` (`9d75ce6`, `MADV_HUGEPAGE` absent), `lazy-frame` (`c2b9ff1`), `mcjc_checkcast`/`mcjc_instanceof` `432/464 -> 32 B` shrink (`1e291ef`), `inline-fast-ops` (`0b93aad`), widened sealed-hierarchy & `IndyLambda` devirt (`056c320`), `McjMapImpl` + push-free `rt_List_get` (`3479b77`), `rt_String_*`/`rt_SB_*` devirt + 128 B inline STW `mcj_new_String()` tail (`6beab66`), `kPfLen 16 -> 2` + ascending FIFO `gc_rebuild_free_list` (`e74e9cf`), dtor-free `GcObjBuf` (`19b4c9d`), opt-in `unwind-frames` (`d4e194d`), GC-leaf `McjListVec::backing_` (`c5776be`), two-pass `vdisp`-hub guards + `clinit_covered_by` + 16-slot mixed `vdisp` cache (`c479e3c`), outlined collection/map fast paths + TLS user-list caches (`4f99832`), leaf STW alloc fast paths + TLS `mcj_find_class_info_exact` cache (`6a59d4f`), bounded builtin-backed `vdisp`-hub splitting (`a195961`), `IHM`/`CHM` set & map fast paths + null-guarded `v.visit()` (`7873e2e`), partial-slab slack + `gc_soft_threshold` + `free_slabs` reserve + contiguous-word `gc_rebuild_free_list` + slim `ParMarkVisitor` (`c5ea425`), R8 hot-IR optimization (`18721c0`: `byte[]`/`boolean[]` dataflow `arrz 733 -> 0`, `willreturn` on `emit_gc_keep_*` + `elems.ptr` LICM, builtin-interface CID-bitset `checkcast`/`instanceof`, direct `MCJ_CLS_ARR_{OBJECT,STRING}` & 1-D array casts, `hashCode`/`equals` split), `rt_Map_getOrDefault` + sharded `CHM`/`IHM`/`flat_rehash` fast paths (`f943ca7`), and ascending bitmap-run `gc_refill_dirty_slab_tls` + thin `mcj_gc_alloc_slow` (`c7b55f7`). Follow-up commits landed call-site `notail call ... noinline` on split-vdisp edges + removing fn-level `noinline` (`683d521`: `noinline` `1,727 -> 0` on `R8` / `2,202 -> 0` on `CustomD8` / `745 -> 0` on `turbine`, bounded pure-user `vdisp` split `in >= 16, out <= 16`, `R8` `notail 9,459 -> 8,093`) and leaf TLS `mcj_alloc_map_fast` + chunked 3-way `RbTreeMap` replacing `std::map` + namespace-scope `kCachedBoolTrue` + `McjFastIter::j_next` polish (`38a7448`: `McjMapBase::McjMapBase` `1,046 -> 229 B`, `new_*Map`/`Set` `−20..−28%`, `RbTreeMap` `−20..−45%`, `iter_*set` `−13..−24%`), plus sub-word & cross-word contiguous bump runs in `gc_refill_dirty_slab_tls` (`e16a84d`: `kMinBumpRun=16`, `GcSlab::scan_bit` in padding, SWAR `r16` sparse fast path, `−25.9%..−44.0%` on `95–98.4%`-empty slabs, `−18.2%` clustered, `−16.0%` alternating, UBSan/TSan/ASan/`50×` soak clean). Beats JVM 17 wall-clock on `Hello` (`0.81 s` vs `1.93 s`), `gson` (`2.06 s` vs `5.14 s`), and `mem20` (`6.30 s` vs `10.11 s`), with `mem120` at `18.89 s`.
- **Remaining gap:** Close the remaining `+8.6–11.6 s` multi-core wall-clock gap on full 154-JAR `memories` vs quiet JVM 17 (`81.36 s` at `8G` on `dfbf6f9` vs `69.80–72.79 s` wall, despite `−60.7%` lower total user CPU), focused on `Enqueuer > Grow the tree.`, `Remove dead code`, and `Inlining`.

**Remaining acceptance criteria:**
- `r8 --release --min-api 26 ...` shrinks and dexes full 154-JAR `memories` end-to-end natively with `--no-java-fallback` faster than JVM `R8` (`< 70 s` wall) and passes `dexdump -f`.

---

## FR-48 (P0): Unblock Real Chromium AOT `javac` / `ErrorProne+NullAway` / AP `turbine` & Fix `apksigner --gc=none` Sign

Real Chromium `chrome_public_apk` verification on `ffe50a8` (`--aot-opt=all`, `90.3–92.2%` idle) confirmed `manifest_merger_stw` (`59.8 ms` vs `640.8 ms` = `10.71×`, byte-exact `92,592 B`), `apksigner_stw` (`verify` `1.13 s` @ `104 MiB`, `sign` `3.19 s` @ `488 MiB`, APK + `.idsig` exact), `turbine_worker_stw` (`base_java` `18.6 ms` @ `100M` / `166 MiB`, `ui_no_recycler_view_java` `88.0 ms` @ `100M` / `212 MiB`, exact), `custom_d8_upstream_stw` (`path_utils_java` `101.9 ms` = `15.41×`, `chrome_java.dex.jar` merge `2.55 s` = `1.50×`, `final_dex` `1,033` JARs `22.74 s` @ `512M` / `−21.7%` user CPU, `10/10` exact), `javac_ap_worker_stw` (`SampleFeature.java` `125.1 ms` warm = `6.88×`, exact), and `javac_ep_worker_stw` (`Buggy.java` `65.0 ms` warm, exact `[SelfEquals]` + `[NullAway]`). The following real-target blockers remain:

1. **P0 — Missing `java.lang.String.translateEscapes()` (`src/native/runtime/mcj_rt_builtins.def`):**
   - Blocks real Chromium `javac_worker_stw` and `javac_ep_worker_stw` on `path_utils_java` (`1f`), `chrome_java` `1f` (`IntentHandler.java`), and `chrome_java` full (`1,804f`, `963` CP JARs).
   - Error: `java.lang.NoSuchMethodError: java/lang/String.translateEscapes()Ljava/lang/String;` at `com.sun.tools.javac.parser.JavaTokenizer.readToken(JavaTokenizer.java)`.
   - Implement Java 15+ `String.translateEscapes()` (standard backslash escapes `\b \t \n \f \r \s \" \' \\`, octal `\0..\377`, and line continuations `\<LF>`, `\<CR>`, `\<CR><LF>`, throwing `IllegalArgumentException` on invalid/truncated escapes) and register in `mcj_rt_builtins.def`.

2. **P0 — Missing `java.util.stream.IntStream.iterate(int, IntUnaryOperator)` (`src/native/runtime/mcj_rt_builtins.def`):**
   - Blocks real Chromium `javac_worker_stw` and `javac_ep_worker_stw` on `base_java` (`46f`, `53` CP JARs).
   - Error: `java.lang.NoSuchMethodError: java/util/stream/IntStream.iterate(ILjava/util/function/IntUnaryOperator;)Ljava/util/stream/IntStream;` at `com.sun.tools.javac.jvm.ClassReader$TypeAnnotationStructuralTypeMapping.visitClassType(ClassReader.java)`.
   - Implement `IntStream.iterate(int seed, IntUnaryOperator f)` (and consider sibling `LongStream.iterate` / `DoubleStream.iterate` and the 3-arg `hasNext` overload) and register in `mcj_rt_builtins.def`.

3. **P1 — Stateless 1-shot CLI mode on `--aot` `McjNosToolWorker`:**
   - Currently `runner/McjNosToolWorker.java` only accepts framed stdin under `mcj-nos pool --exec` when launched with `--aot` (no stateless 1-shot CLI entrypoint).
   - Support direct 1-shot invocation (e.g. `javac_worker_stw --oneshot ...` or `-- ...`) so Zero-Daemon Tier 1 and ephemeral CQ/RBE containers can execute sealed `javac` / `javac + ErrorProne + NullAway` / `javac + MIP` with zero resident daemon.
   - Integration note: Chromium's `gen/tools/android/errorprone_plugin/errorprone_plugin.build_config.json` includes `obj/build/android/build_java.javac.jar` and `../../third_party/android_build_tools/error_prone_javac/cipd/javac.jar` on `-processorpath` alongside `error_prone_core.jar`, `nullaway.jar`, and `errorprone_plugin.javac.jar`; callers either strip those two or seal them.

4. **P1 — `apksigner --gc=none sign` regression:**
   - Signing 823 MB `ChromePublic.apk` with `--v4-signing-enabled true` using `apksigner` (`--gc=none`) fails immediately in `26–33 ms` (`~26 MiB` RSS, even with `--mcj-gc-arena=2G`) with `rc=1` and `Exception in thread "main" [C@<hex>`.
   - `apksigner_stw` (`--gc=stw`) succeeds `100%` bit-exact (`3,194.6 ms`, `487.9 MiB` RSS vs JDK 23 `3,451.1 ms`, `2,594.0 MiB` RSS; `apk_exact=True`, `idsig_exact=True`).
   - Fix the `--gc=none` exception / `char[]` handling on `sign` (Chromium currently routes `apksigner` to `apksigner_stw`).

5. **P2 — `turbine_worker_stw` AP probe `ClassLoader.<init>(ClassLoader)` mismatch:**
   - On `chrome_java` (`6/830` Chromium targets using `ModuleInterfaceProcessor`), `turbine_worker_stw` still throws `java.lang.NoSuchMethodError: java/lang/ClassLoader.<init>(Ljava/lang/ClassLoader;)V` at `com.google.turbine.binder.Processing.processorLoader(Processing.java)`, even though `src/native/aot_dispatch.cpp:203` already maps `rt_ClassLoader_init_CL`.
   - Fix dispatch/emission for subclasses calling `super(parent)` so sealed/AP Turbine (or a clear diagnostic) works on Chromium's 6 AP targets.

**Acceptance criteria:**
- `javac_worker_stw` and `javac_ep_worker_stw` compile real Chromium `path_utils_java` (`1f`), `base_java` (`46f`), and `chrome_java` (`1f` `IntentHandler.java` & `1,804f` clean, `963` CP JARs) with `100%` `.class` SHA-256 parity and matching Error Prone / NullAway diagnostics vs JDK 23.
- `javac_worker_stw` / `javac_ep_worker_stw` support stateless 1-shot CLI execution without `mcj-nos pool`.
- `apksigner` (`--gc=none`) `sign --v4-signing-enabled true` passes on 823 MB `ChromePublic.apk` with exact APK + `.idsig` SHA-256 parity (or cleanly rejects unsupported mode if intentional).
- `turbine_worker_stw` resolves `ClassLoader.<init>(ClassLoader)` in `Processing.processorLoader` (removing the `NoSuchMethodError`).

---

## FR-49 (P0): Close Last 2 Real-Chromium Blockers (`String.stripIndent`, Regex Lookbehind) & Bound Pool RSS

All 5 items in FR-48 were verified **FIXED** on `4ce57b5` (`--aot-opt=all`, `98.6%` idle):
- `javac_worker_stw`: `path_utils_java` (`1f`) `175.1 ms` `--oneshot` (`5.62×`) / `95.0 ms` warm pool (`10.37×`), `base_java` (`46f`) `383.7 ms` (`4.29×`) / `266.6 ms` (`6.18×`), `chrome_java` `1f` (`IntentHandler.java`, `963` CP JARs) `809.2 ms` (`2.67×`) / `149.2 ms` (`14.47×`) — **all 100% `.class` SHA-256 exact**.
- `turbine_stw`: `base_java` `51.9 ms` (`12.44×`, exact), `ui_no_rv` `171.8 ms` (`5.72×`, exact).
- `turbine_ap_worker_stw` (sealed 10 MIP JARs): real `chrome_java` (`1,624f`, `16` srcjars, `646` CP JARs) `1,383.0 ms` warm (`1.81×` vs JDK 23 `2,502.6 ms`), **`2,873/2,873` `.class` exact**.
- `apksigner` (`--gc=none`): 131 MB `ChromePublic_incremental.apk` `sign --v4-signing-enabled true` `671.4 ms` (`2.10×`, APK + `.idsig` exact), full 823 MB `ChromePublic.apk` `rc=0`.

Only the following gaps remain:

1. **P0 — Missing `java.lang.String.stripIndent()` (`src/native/runtime/mcj_rt_builtins.def`):**
   - Sole remaining blocker for real Chromium full-target AOT `javac` (`chrome_java` `1,804f` clean in both `javac_worker_stw` and `javac_ap_worker_stw`, and any `.java` file using text blocks `"""..."""`).
   - Error: `java.lang.NoSuchMethodError: java/lang/String.stripIndent()Ljava/lang/String;` at `com.sun.tools.javac.parser.JavaTokenizer.readToken(JavaTokenizer.java)`.
   - Implement Java 15+ `String.stripIndent()` per JLS/Javadoc (strip common leading whitespace across non-blank lines, trailing whitespace per line, normalize `\r\n`/`\r` to `\n`).

2. **P0 — `java.util.regex.Pattern` `'(?...)'` zero-width assertion (lookbehind) in Error Prone (`javac_ep_worker_stw`):**
   - Sole remaining blocker for real Chromium `javac_ep_worker_stw` (`path_utils_java` clean & negative, `base_java` `46f`; synthetic `Buggy.java` already passes at `147.1 ms` `--oneshot` / `65.3 ms` warm pool, `exact_stderr=True`).
   - Repro (triggered by `TimeUnitMismatch` / `ArgumentSelectionDefectChecker`):
     - `java.lang.ExceptionInInitializerError` at `com.google.errorprone.bugpatterns.time.TimeUnitMismatch.unitSuggestedByName(TimeUnitMismatch.java)`
     - `Caused by: java.util.regex.PatternSyntaxException: Invalid '(?...)' zero-width assertion in regular expression` at `com.google.common.base.Splitter.onPattern(Splitter.java)` <- `com.google.errorprone.names.NamingConventions.<clinit>(NamingConventions.java)`.
   - Support lookbehind zero-width assertions (`(?<=...)`, `(?<!...)`) in `mcj`'s `java.util.regex.Pattern` engine (or whatever `(?...)` construct `NamingConventions.<clinit>` compiles via `Splitter.onPattern`).

3. **P1 — Total-RSS bounding / `madvise(MADV_DONTNEED)` arena release for long-lived `--exec` STW pool workers:**
   - Measured on `turbine_worker_stw` (`W=8`) during real `chrome_public_apk` builds: **`1.46 GiB`/worker (`11.7 GiB` across `W=8`)** after `base_sig`, and `6.5 GiB` during clean builds, even with `--mcj-gc-arena=100M` (and `213.1` vs `213.0` vs `203.9 MiB` across `cache=256M/ast=128M`, `cache=64M/ast=32M`, `cache=64M/no-ast` on 3×(`base_java`+`ui_no_rv`)).
   - `--mcj-gc-arena` bounds *per-arena* allocation size, not cumulative multi-arena retention across jobs.
   - Request either a total-heap/RSS cap flag or returning empty/unused STW arenas to the OS (`madvise(MADV_DONTNEED)` / `munmap`) between pool requests so `W=8` stays under `~2–3 GiB` total RSS on dev laptops.

4. **P2 — `turbine_ap_worker_stw` `META-INF/TRANSITIVE/*.turbine` proto determinism on `chrome_java`:**
   - On real `chrome_java`, `3,803/3,803` ZIP entry names and `2,873/2,873` `.class` entries match JDK 23 verbatim (`cls_exact=True`).
   - Only `META-INF/TRANSITIVE/*.turbine` proto bytes differ (e.g., `android/appwidget/AppWidgetProvider.turbine`, `org/chromium/chrome/browser/tab/TabObserver.turbine`, `android/content/BroadcastReceiver.turbine`).
   - Ensure deterministic serialization order / contents for `META-INF/TRANSITIVE/*.turbine` so the whole JAR SHA-256 matches JDK 23.

**Acceptance criteria:**
- `javac_worker_stw` and `javac_ap_worker_stw` compile real Chromium `chrome_java` (`1,804f`, `963` CP JARs) cleanly (both `--oneshot` and `--exec` pool) with `100%` `.class` SHA-256 parity vs JDK 23.
- `javac_ep_worker_stw` passes real Chromium `path_utils_java` and `base_java` with Chromium's exact `errorprone.py` flags (both clean pass and negative diagnostic parity vs JDK 23).
- `turbine_worker_stw` (`W=8`) returns unused STW arenas between jobs (or obeys a total-RSS cap), keeping `W=8` well below `11.7 GiB` across `base_sig`.
- `turbine_ap_worker_stw` produces whole-JAR SHA-256 parity (including `META-INF/TRANSITIVE/*.turbine`) on `chrome_java`.

---

## FR-50 (P0): `CharBuffer.asReadOnlyBuffer()` (Real Chromium `base_java` ErrorProne), Per-Socket Pool Lock, & Warm `chrome_java` Pool Speed

All 4 items of FR-49 were verified on `fa00979` (`--aot-opt=all`, `90.5%` idle):
- **FR-49 #1 (`String.stripIndent()`):** **FIXED** — real Chromium `chrome_java` full (`1,804f`, `3,760` classes, `963` CP JARs) compiles **100% SHA-256 exact** on `javac_worker_stw` (`--oneshot` **`22.50 s` = `1.40×` vs JDK 23 `31.50 s`, `−83.2%` user CPU**; cold pool `24.24 s`) and `javac_ap_worker_stw` (`3,760/3,760` + gen exact).
- **FR-49 #2 (Regex lookbehind):** **FIXED** — real Chromium `path_utils_java` passes Error Prone + NullAway (clean `823.3 ms` `--oneshot` `3.78×` / `426.8 ms` pool `7.30×`; negative `[SelfEquals]` `440.8 ms` `8.30×` / `143.9 ms` `25.41×`; both `exact=True`).
- **FR-49 #3 (`MADV_DONTNEED` trim):** **FIXED** — `turbine_worker_stw` drops `207.6 -> 157.9 MiB` (`--mcj-gc-trim --mcj-gc-max-heap=512M`); `javac_worker_stw` drops `chrome_java` `1f` `VmHWM 1,581.1 -> VmRSS 520.4 MiB` (`−67.1%`).
- **FR-49 #4 (`turbine_ap_worker_stw` determinism):** **FIXED** — real `chrome_java` (`1,624f`, `16` srcjars, `646` CP JARs) runs in **`1,623.0 ms` warm (`2.45×` vs JDK 23 `3,976.6 ms`)** with **`sha_exact=True`** across all `3,803/3,803` entries (including `META-INF/TRANSITIVE/*.turbine`).

Remaining items:

1. **P0 — `CharBuffer.asReadOnlyBuffer()` abstract/missing implementation (`javac_ep_worker_stw` on real Chromium `base_java`):**
   - After FR-49 unblocked `path_utils_java`, real Chromium `base_java` (`46f`, exact `errorprone.py` flags) fails inside `BugPattern: FieldCanBeFinal` on `BinderCallsListener.java:5`:
     - `java.lang.RuntimeException: java.lang.AbstractMethodError: asReadOnlyBuffer()Ljava/nio/CharBuffer;`
     - `at com.google.errorprone.fixes.SuggestedFixes$FixCompiler$1.getCharContent(SuggestedFixes.java)`
     - `at com.google.errorprone.fixes.SuggestedFixes.compilesWithFix(SuggestedFixes.java)`
     - `at com.google.errorprone.bugpatterns.FieldCanBeFinal.matchCompilationUnit(FieldCanBeFinal.java)`
   - Implement `CharBuffer.asReadOnlyBuffer()` (and ensure `HeapCharBuffer` / concrete subclasses inherit or override it cleanly) so `SuggestedFixes$FixCompiler` works on real Chromium `base_java` and larger targets.

2. **P1 — Per-socket lock file in `src/nos/pool.cpp` (`<socket>.lock` instead of `flock(parent_path(--socket))`):**
   - `src/nos/pool.cpp:176-179, 702-707` calls `flock(LOCK_EX | LOCK_NB)` on `parent_path(--socket)`.
   - Two independent `--exec` pools placed in the same runtime directory (e.g., `/tmp/mcj-nos-<uid>/turbine-aot.sock` and `/tmp/mcj-nos-<uid>/javac-aot.sock`) collide on `"pool directory in use"` and hit a `15.0 s` `pool startup timed out` unless manually isolated in separate subdirectories.
   - Lock `<socket>.lock` (or a per-socket hash lockfile) so multiple pools can coexist cleanly in one runtime directory.

3. **P2 — Warm pooled `javac_worker_stw` slowdown on repeated 1,804-file `chrome_java` compiles:**
   - On `chrome_java` full (`1,804f`, `963` CP JARs): `--oneshot` ran **`22.50 s`** (`1.40×` vs JDK 23 `31.50 s`) and cold pool ran **`24.24 s`**, while warm pooled `chrome_java` slowed to **`33.96 s`** (`4,535 MiB` RSS; `CACHE hits=6151 misses=964`).
   - Profile post-job cache / heap fragmentation across repeated large compiles (likely triggered by the post-flush `System.gc()` + retained 185 MiB JAR cache or slab fragmentation).

**Acceptance criteria:**
- `javac_ep_worker_stw` passes real Chromium `base_java` (`46f`) with exact `errorprone.py` flags (clean pass + negative diagnostic parity vs JDK 23).
- Two `mcj-nos pool` instances with distinct `--socket` paths in the same directory start concurrently without locking out each other.
- Warm pooled `javac_worker_stw` matches or beats `--oneshot` (`<= 22.5 s`) on repeated full `chrome_java` (`1,804f`) compiles.

---

## FR-51 (P1): Pooled `McjNosTurbineWorker` `tabmodel/internal` Mismatch & Live `chrome_java` Warm-Pool Slowdown Addendum

*(Note: FR-50 #1 [`2be5f6a`: `Buffer.asReadOnlyBuffer()`] and FR-50 #2 [`fe8e98c` / `e69872d`: per-socket `<socket>.lock`] landed on `origin/main` at `e69872d`; not yet rebuilt/verified on Chromium.)*

Full-graph Chromium `chrome_public_apk` Phase 12 verification on `fa00979` (`30,099` tool calls, `fb=0`, `bad=0`, **`0` `stripIndent` fallbacks**, **ALL `830/830` `*.javac.jar` 100% SHA-256 exact**, Zero-Daemon Clean W1 `108.18 s` = `3.20×` / W2 `148.19 s` = `2.30×`, Zero-JVM AOT Pool peak RSS `15.5–15.9 GiB` [`−40%` vs `25.9–27.8 GiB`]) surfaced:

1. **P1 — `McjNosTurbineWorker` (`turbine_worker_stw` AST-cached pool) `1/817` JAR mismatch on `tabmodel/internal`:**
   - Across all `817` Chromium `*.turbine.jar` files in `chrome_public_apk`, `816/817` — including `chrome_java.turbine.jar` (`d8107b3e`) via `turbine_ap_worker_stw` — are 100% SHA-256 identical to Stock JDK 23.
   - Stateless `turbine_stw` in Zero-Daemon mode also matches Stock on `obj/chrome/browser/tabmodel/internal/java.turbine.jar` (`e4b16a4e`).
   - ONLY pooled `turbine_worker_stw` (run with `--cache-asts --ast-cache-max-mb 128 --mcj-gc-trim --mcj-gc-max-heap=512M`) produced `436f5f6a` instead of Stock `e4b16a4e` on `obj/chrome/browser/tabmodel/internal/java.turbine.jar` (a non-AP mixed Kotlin+Java target).
   - Points directly to AST-cache or per-job state contamination in `runner/McjNosTurbineWorker.java` (verify with `--cache-asts` off vs on, and diff ZIP entries between `436f5f6a` and `e4b16a4e`).

2. **P2 — Live Chromium build confirmation for FR-50 #3 (`chrome_java` warm-pool `javac_worker_stw` slowdown):**
   - On `chrome_java` (`1,804` files) during live `chrome_public_apk` builds:
     - Warm pooled `javac_worker_stw`: **`35.0–39.3 s`**
     - Stateless `--oneshot` `javac_worker_stw` (with free cores): **`17–21 s`**
     - Warm HotSpot C2 JVM: **`15.7 s`** (incremental `mixed` fallback) / `36.1 s` (Clean W1)
   - This accounts for the incremental regression in pure Zero-JVM pool mode (`10file_mixed_sig` `28.8 → 41.4 s`, `base_sig` `34.2 → 45.5 s`).

**Acceptance criteria:**
- Pooled `turbine_worker_stw` (with `--cache-asts`) produces SHA-256 `e4b16a4e` on `obj/chrome/browser/tabmodel/internal/java.turbine.jar` (`817/817` `*.turbine.jar` exact).
- Warm pooled `javac_worker_stw` avoids the `17–21 s → 35–39 s` slowdown on repeated `1,804f` `chrome_java` compiles (tracked alongside FR-50 #3).
