# Feature Requests for `mcj`

---

## FR-8 (P0): Native AOT `d8` / `r8` Execution (SDK-Tool Phase B in `libmcj_rt.a`)

**Current status (Phase B5 + B6-A + B6-B complete):**
- **`D8` runs 100% natively** (`Hello`, `gson` **`0.34 s`** vs `1.53 s` JVM 17 = **`4.5×` faster**, bit-exact SHA-256; XL `byte-buddy` `3.62 s` @ `969 MiB` RSS at `512M` / `3.21 s` at `4G`; `core-1.13.1`, 20-JAR `memories`, `dexdump -d` OK; `chrome_java` **`2.36 s`** vs `4.01 s` JDK 23 = **`1.70×`**, `1,033`-JAR `final_dex` `4G` **`18.48 s`** [best `18.47 s`, `RSS 5.84 GiB` `−10.9%`] vs `20.27 s` JDK 23 = **`1.10×`**, `10/10` bit-exact; `10.2k`-class `real_10k` `2G` **`7.22 s`** [best `7.18 s`, `RSS 2.80 GiB` `−24.8%`] vs `8.73 s` JDK 23 = **`1.21×`**; standalone `turbine 5k 1G` **`5.98 s`** [best `5.88 s`, `RSS 2.38 GiB` `−15.5%`] — FR-41 & FR-44 closed).
- **`R8` runs 100% natively end-to-end**, including full 154-JAR `memories` (`--mcj-gc-arena=4G..8G`, `--aot-opt=all`): improved from `399.27 s` pre-B5 → `154.42 s` → **`121.32 s`** (`b87665b`) → **`112.18 s`** (`5f42a0c`) → **`84.68 s`** (`bafb7e6`) → **`83.10 s`** (`b0785a2` `4G`, `RSS 7.27 GiB` `−30.1%`, `2` arenas) → **`81.36 s`** (`dfbf6f9` `8G`) → **`80.53 s`** mean at `8G` (best **`80.20 s`**, `4G` `83.33 s`, zero regression vs `4716307` `80.54 s`, `dtor 836 ms`) on `f3e9250` → **`78.62 s`** mean at `8G` (best **`78.16 s`**) on **`2aeb793`** (**`−49.1%`** vs `154.42 s` ref, **`−1.91 s`** vs `f3e9250`, **`+6.33 s` (`1.09×`)** vs interleaved JDK 17 `72.29 s`), with **`26` cycles**, pause **`2.45 s`**, `2` arenas, `RSS 10.64 GiB`, user CPU **`249.27 s`** (**`−62.5%`** vs JDK 17 `665.09 s`), `r8_aot` binary **`111.82 MB`** (`−1.41 MB`), and `4G` **`80.99 s`** mean (best **`80.43 s`**, `−2.34 s` vs `f3e9250`, `RSS 7.04 GiB` — faster at `4G` than `dfbf6f9` was at `8G`; `vol_cs −14.8%`), `6/6` deterministic AOT SHA-256 + `dexdump -c/-d` PASS + `dexdump -f` 100% identical across all 6 tables (`39,745` str / `12,866` type / `13,168` proto / `40,909` field / `53,869` mth / `11,174` cls). Key wins stacked through `dfbf6f9`: `dynamic_cast` elimination + Itanium offset-0 `obj_vptr` fast paths (`328b4ad`), futex-parked mark workers + parallel arena-indexed STW sweep + 64-bin `large_cache` (`9d75ce6`, `MADV_HUGEPAGE` absent), `lazy-frame` (`c2b9ff1`), `mcjc_checkcast`/`mcjc_instanceof` `432/464 -> 32 B` shrink (`1e291ef`), `inline-fast-ops` (`0b93aad`), widened sealed-hierarchy & `IndyLambda` devirt (`056c320`), `McjMapImpl` + push-free `rt_List_get` (`3479b77`), `rt_String_*`/`rt_SB_*` devirt + 128 B inline STW `mcj_new_String()` tail (`6beab66`), `kPfLen 16 -> 2` + ascending FIFO `gc_rebuild_free_list` (`e74e9cf`), dtor-free `GcObjBuf` (`19b4c9d`), opt-in `unwind-frames` (`d4e194d`), GC-leaf `McjListVec::backing_` (`c5776be`), two-pass `vdisp`-hub guards + `clinit_covered_by` + 16-slot mixed `vdisp` cache (`c479e3c`), outlined collection/map fast paths + TLS user-list caches (`4f99832`), leaf STW alloc fast paths + TLS `mcj_find_class_info_exact` cache (`6a59d4f`), bounded builtin-backed `vdisp`-hub splitting (`a195961`), `IHM`/`CHM` set & map fast paths + null-guarded `v.visit()` (`7873e2e`), partial-slab slack + `gc_soft_threshold` + `free_slabs` reserve + contiguous-word `gc_rebuild_free_list` + slim `ParMarkVisitor` (`c5ea425`), R8 hot-IR optimization (`18721c0`: `byte[]`/`boolean[]` dataflow `arrz 733 -> 0`, `willreturn` on `emit_gc_keep_*` + `elems.ptr` LICM, builtin-interface CID-bitset `checkcast`/`instanceof`, direct `MCJ_CLS_ARR_{OBJECT,STRING}` & 1-D array casts, `hashCode`/`equals` split), `rt_Map_getOrDefault` + sharded `CHM`/`IHM`/`flat_rehash` fast paths (`f943ca7`), and ascending bitmap-run `gc_refill_dirty_slab_tls` + thin `mcj_gc_alloc_slow` (`c7b55f7`). Follow-up commits through `2aeb793` landed call-site `notail call ... noinline` on split-vdisp edges + removing fn-level `noinline` (`683d521`), leaf TLS `mcj_alloc_map_fast` + chunked 3-way `RbTreeMap` + `McjFastIter::j_next` polish (`38a7448`), sub-word & cross-word contiguous bump runs in `gc_refill_dirty_slab_tls` (`e16a84d`), bounded `Future.get` caller spin + worker spin tuning (`ceb49d5`), `IdentLock` + `try_identity_lookup_once` + `mcj_alloc_flat_bytes` + leaf TLS alloc + lock-free `IdentityHashMap` snapshot iter (`eff5d35`), and inline dead `getClass`/`Objects.requireNonNull` + exact `checkcast` `unreachable` + `preserve_most` inline stack guard + `g_abs_coll_cache` (`c414cd4`), dropping `pthread_mutex_lock` samples `0.63% → 0.24%` (`−60.5%`) and clearing 7 symbols out of top 20. Beats JVM 17 wall-clock on `Hello` (`0.81 s` vs `1.93 s`), `gson` (`2.06 s` vs `5.14 s`), and `mem20` (`6.30 s` vs `10.11 s`), with `mem120` at `18.89 s`.
- **Remaining gap:** Close the remaining `+6.33 s` multi-core wall-clock gap on full 154-JAR `memories` vs interleaved JDK 17 (`78.62 s` mean / `78.16 s` best at `8G` on `2aeb793` vs `72.29 s` wall, `+8.62 s` vs `< 70 s` target, despite `−62.5%` lower total user CPU), focused on `primary-processor` `58%` vs `67%` wave-skew/dispatch (since `Future.get` spin cut `vol_cs` without moving utilization), `rt_Collection_contains` / `add_identity_set_slow` / `vdisp__apply`, and `r8.graph.{n5,H4,H2,P4}.a` + `V40.get`.

**Remaining acceptance criteria:**
- `r8 --release --min-api 26 ...` shrinks and dexes full 154-JAR `memories` end-to-end natively with `--no-java-fallback` faster than JVM `R8` (`< 70 s` wall) and passes `dexdump -f`.

---

## FR-52 (P1): Closed-World AOT Escape Analysis & Stack Allocation / Scalar Replacement (SROA)

**Goal:** Eliminate short-lived heap allocations (`Iterator`, `Optional`, `Pair`, `StringBuilder`, boxed `Integer`/`Long`, small varargs `Object[]`) at AOT compile time instead of adding a complex concurrent/generational GC. Because this runs purely in the AOT compiler / LLVM pipeline, it adds **zero runtime write barriers** and speeds up both short ephemeral CLI tools (`50 ms–2 s`) and heavy compilers (`javac`, `d8`/`CustomD8`, `ErrorProne`, `r8`).

**Suggested phased approach:**
1. **Intra-procedural escape analysis (post-devirt & inlining):** Identify `mcj_alloc` and bounded `mcj_alloc_array` calls whose results never escape the current frame (never stored to heap/static fields, never returned or thrown, and only passed to inlined functions or helpers annotated `nocapture`).
2. **Stack lowering & LLVM SROA:** Replace non-escaping allocations with stack `alloca` + `llvm.lifetime.start` / `llvm.lifetime.end` so LLVM's SROA decomposes primitive and scalar fields directly into SSA registers — eliminating object-header initialization, GC allocation traffic, and GC root/heap tracing.
3. **Prioritize highest-frequency patterns:**
   - `for-each` `Iterator` instances
   - Non-escaping varargs `Object[]` arrays
   - `StringBuilder` concatenation chains
   - `Optional` wrappers
   - Boxed primitives (`Integer`, `Long`, etc.) outside the cache range
4. **Soundness guardrails:**
   - Cap stack-allocated array sizes (e.g., `<= 256 B`).
   - Skip objects with escaping identity (`System.identityHashCode` / reference comparisons escaping the frame), `synchronized` monitors, or finalizers.
   - Ensure any non-SROA'd stack object holding heap references across a safepoint stays visible to GC root scanning — or restrict v1 strictly to safepoint-free / primitive-only objects.

**Acceptance criteria:**
- Non-escaping allocations matching the priority patterns above lower to stack `alloca` / SSA registers under `--aot-opt=all` (measurable reduction in `alloc_MB` and GC cycles under `MCJ_GC_STATS=1` on allocation-heavy microbenchmarks as well as `d8` / `r8` / `javac`).
- Full `tests/aot_spec/`, `tests/runtime/`, and `r8` `mem154` deterministic parity (`dexdump -f`) remain 100% green under ASan/UBSan and `--gc=stw` / `--gc=none`.

---

## FR-53 (P0): `Duration.of(long, TemporalUnit)`, CLDR Locale Adapter, & Adaptive STW Arena Sizing

Real-world 286-target Error Prone + NullAway validation (`javac_ep_worker_stw`) achieved **`285/286` passing** (`2,571 ms` median; `1.84×` wall / `−77%` CPU on a small incremental target + Error Prone + DEX, and `−48%` EP CPU across 8 feature targets), uncovering 2 small runtime blockers and 1 arena-sizing trade-off:

1. **P0 — Missing `java.time.Duration.of(long, TemporalUnit)`:**
   - Hit on a 1,804-file Error Prone target (`640` BugCheckers + NullAway) inside `com.google.errorprone.bugpatterns.CanonicalDuration.lambda$matchMethodInvocation$5`.
   - Implement `Duration.of(long amount, TemporalUnit unit)` in `mcj_rt_builtins.def` / `java.time.Duration` runtime support.

2. **P0 — `java.util.ServiceConfigurationError: Locale provider adapter "CLDR" cannot be instantiated`:**
   - Hit during Error Prone / `javac` diagnostic formatting on the 1,804-file target and on the sole failing target out of `286` (`285/286` passed).
   - Provide or safely fall back from the `CLDR` locale provider adapter so `javac` / Error Prone diagnostic formatting never throws `ServiceConfigurationError`.

3. **P1 — Adaptive STW arena sizing across small vs. giant worker targets:**
   - Setting `--mcj-gc-arena=4G` across `W=8` concurrent `javac_worker_stw` workers sped up an isolated 1,804-file compile (`29 s -> 16.2 s`) but regressed 821-target parallel clean CPU by **`+47%` (`1,746 s -> 2,564 s`)** vs. `1G` due to multi-worker arena/page-fault overhead.
   - Conversely, a `1G` arena on a 1,804-file Error Prone compile (`640` checkers + NullAway) GC-thrashed (`811 s`).
   - Support adaptive arena growth (start small per worker, scale arena size dynamically on high-allocation targets, and release excess memory afterward via `MADV_DONTNEED` / arena unmap) to eliminate the manual arena trade-off.

**Acceptance criteria:**
- `286/286` targets (plus the 1,804-file Error Prone + NullAway target) pass cleanly on `javac_ep_worker_stw` without `Duration.of` or `CLDR` errors.
- A single default arena configuration avoids both the `+47%` multi-worker clean CPU regression on small targets and GC thrashing on giant Error Prone targets.

---

## FR-54 (P0): Windows x86_64 (`--target windows-x86_64`) Cross-Compilation via MinGW-w64 SEH

**Goal:** Enable Linux-to-Windows PE32+ `.exe` (and `.dll` with `--shared`) cross-compilation in `mcj aot` using Clang/LLVM + MinGW-w64 SEH (`x86_64-w64-windows-gnu`), enabling native Windows executables from Java/Android bytecode (specifically `realart` / Chromium APK bringup).

**Implementation scope:**
1. **Cross-toolchain & target driver (`src/native/aot_compiler.cpp`, `src/native/aot_types.h`, `src/main.cpp`):**
   - Add `--target windows-x86_64` (triple `x86_64-w64-windows-gnu`) and `--subsystem console|windows` (default `console`, passing `-Wl,--subsystem,console|windows`).
   - Auto-discover the MinGW-w64 sysroot (`$MCJ_MINGW_SYSROOT`, `~/.local/cross/usr`, or system `/usr/x86_64-w64-mingw32`) and invoke Clang (`--target=x86_64-w64-windows-gnu --sysroot=<sysroot>`). Confirmed on this host with Clang 19 + `~/.local/cross/usr` (GCC 15-posix MinGW sysroot) that both `mcj_rt_layout_probe.cpp` (`-S -emit-llvm`) and `mcj`'s LLVM IR compile cleanly to COFF `.obj` without executing a Windows binary.
   - Cross-build & cache static `libz.a` on demand when absent from the MinGW sysroot; extend `ensure_openssl_static_lib` (`src/native/aot_compiler.cpp:205`) with `./Configure mingw64` when crypto APIs are used (remaining optional via `-DMCJ_HAS_OPENSSL=0`).
   - Produce **self-contained standalone PE32+ `.exe` binaries** (zero sidecar MinGW DLLs): link MinGW runtimes statically (`-static-libgcc -static-libstdc++ -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic`, all static `.a` archives are present in `~/.local/cross/usr`), replace POSIX link flags (`-ldl -rdynamic` at `src/native/aot_compiler.cpp:1318`, `-lpthread`) with Win32 equivalents (`-lpsapi`, `-Wl,--export-all-symbols` when JNI is present), and ensure runtime startup remains compatible with a trailing ZIP/APK overlay appended to the `.exe`.
2. **LLVM IR codegen adjustments (`src/native/aot_llvm.h`, `src/native/aot_llvm_bc.cpp`, `src/native/aot_llvm_meta.cpp`):**
   - Add `LlvmTuEmitter::is_windows()` (`src/native/aot_llvm.h:150`).
   - **MinGW SEH personality (1-symbol swap):** Emit `@__gxx_personality_seh0` instead of `@__gxx_personality_v0` (`src/native/aot_llvm_bc.cpp:3606-3607`, `src/native/aot_llvm_meta.cpp:1958,1972,2007`); retain Itanium `landingpad`, `_ZTIP6McjObj`, and `__cxa_begin_catch`/`__cxa_end_catch` (verified on Clang 19).
   - **Win64 JNI ABI fix:** `jni_type()` at `src/native/aot_llvm_bc.cpp:2548-2555` (used at `2606-2610`) attaches `signext`/`zeroext` to `i8`/`i16` whenever `em.is_x86_64()`. Win64 ABI does **not** sign/zero-extend sub-32-bit integer params/returns in registers — gate with `em.is_x86_64() && !em.is_windows()`.
3. **Win32 memory & STW GC port (`src/native/runtime/mcj_rt_core.cpp`):**
   - Port `mmap`/`munmap`/`madvise`/`mincore` (`494,504,509,663,873,1017-1020,1085-1110,2074,2140,2258,2941,3364-3380,3625`; `mcj_rt_io.cpp:1860`) to `VirtualAlloc`/`VirtualFree` (`MEM_DECOMMIT`/`MEM_RESET` for `MADV_DONTNEED`) and `posix_memalign` (`350,370`) to `_aligned_malloc`/`_aligned_free`.
   - **Fix `VirtualAlloc` partial-unmap constraint:** `gc_map_arena_locked` (`mcj_rt_core.cpp:1082-1110`) trims 2 MiB alignment head/tail with partial `::munmap()`. Windows `VirtualFree(..., 0, MEM_RELEASE)` forbids partial unmapping — store `raw_base` separately from aligned `base` (or use `VirtualAlloc2` with `MEM_ADDRESS_REQUIREMENTS`).
   - **STW GC suspend/resume** (Phase 1: `--gc=none` bringup; Phase 2: `--gc=stw`): replace `pthread_t`/`pthread_kill(SIGXCPU)`/`setjmp`/`sem_wait` (`467-470,691,883-965,2349-2445,2820-2822,3254-3267`) with Win32 thread `HANDLE` (`DuplicateHandle`), `SuspendThread`, `GetThreadContext(CONTEXT_INTEGER)` (directly captures `RAX..R15, RSP`), and `ResumeThread`, reusing the existing `defer_depth` abort-and-retry loop (`2322-2445`) so threads holding CRT/GC locks resume and retry.
   - Replace `pthread_getattr_np`/`pthread_attr_getstack` (`952-965,4313-4337`) with `GetCurrentThreadStackLimits(&low, &high)`; verify `_Unwind_Backtrace`/`_Unwind_GetRegionStart` (`4287-4351`) on MinGW SEH (or `RtlCaptureStackBackTrace`/`RtlLookupFunctionEntry`). Note that futex paths, parallel mark workers, and `mallopt`/`malloc_trim` are already `#if __linux__`/`__GLIBC__` guarded; port `nanosleep` (`2443`) → `std::this_thread::sleep_for`, `environ` (`56,7031`) → `_environ`, `getcwd` (`6978`) → `_getcwd`, and Windows system properties (`6923-6937`).
4. **Win32 JNI loader (`src/native/runtime/mcj_rt_jni.cpp:675-745`):**
   - Replace `dlopen`/`dlsym`/`dlclose`/`dlerror` with `LoadLibraryA`/`GetProcAddress`/`FreeLibrary`/`GetLastError`, `RTLD_DEFAULT` (`681`) with `GetModuleHandleA(nullptr)` + `EnumProcessModules`, and `lib<name>.so` + `:` + `readlink("/proc/self/exe")` (`696-718`) with `<name>.dll` + `;` + `GetModuleFileNameA` + drive-letter/UNC absolute path handling (`715`).
5. **Win32 File / I/O / Zip / Time portability (`src/native/runtime/mcj_rt_io.cpp`, `mcj_rt_math_zip.cpp`, `mcj_rt_security.cpp`, `mcj_rt_util.cpp`, `mcj_rt_jdk_stubs.cpp`, `mcj_rt_builtins.def`):**
   - Add `_O_BINARY` to all `open()` calls (`mcj_rt_io.cpp:3297,3787,5017,5683`; `mcj_rt_math_zip.cpp:2623`) and drop `O_CLOEXEC`/`O_NONBLOCK`.
   - Replace `pread` (`mcj_rt_io.cpp:3467,3732,5705`; `mcj_rt_math_zip.cpp:2457`) with `ReadFile` + `OVERLAPPED`; replace `stat`/`fstat`/`ftruncate` (`3350,3496`) with `_stat64`/`_fstat64`/`_chsize_s`; fix LLP64 `std::ftell`/`std::fseek` (`mcj_rt_io.cpp:116-126`) to `_ftelli64`/`_fseeki64` (prevents 32-bit `long` truncation on >2 GiB files).
   - Never pass `X_OK` to MSVCRT `access()` (`mcj_rt_io.cpp:1746`, aborts on Windows); port `ZipFile` `mmap` (`mcj_rt_math_zip.cpp:2474,2635`) to `CreateFileMappingA`/`MapViewOfFile`; port `mkstemps`/`mkdtemp` (`mcj_rt_io.cpp:1757,2581`), `symlink`/`lstat` (`5863,5997`), `localtime_r` (`mcj_rt_util.cpp:15098`, `mcj_rt_math_zip.cpp:2434`) → `localtime_s`, `timegm` (`mcj_rt_security.cpp:459`) → `_mkgmtime`, `clock_gettime` (`mcj_rt_jdk_stubs.cpp:810`) → `std::chrono`.
   - Un-hardcode `File.separatorChar` / `File.pathSeparatorChar` (`mcj_rt_builtins.def:400,402`) from compile-time `47`/`58` to runtime helpers (`\\` / `;` on Windows).

**Acceptance criteria:**
- `mcj aot --target windows-x86_64` cross-compiles `CoreTest`, `OopAndLambdaTest`, and a JNI DLL smoke test (covering `jbyte`/`jshort`/`jchar`/`jboolean` returns, exceptions, file/zip I/O, and multi-threaded GC) into valid PE32+ `.exe` binaries under both `--gc=none` and `--gc=stw`, and both `--subsystem console` and `--subsystem windows`.
- PE import table inspection (`llvm-objdump -p`) confirms the produced `.exe` imports only standard Windows OS DLLs (zero dependencies on `libstdc++-6.dll`, `libgcc_s_seh-1.dll`, `libwinpthread-1.dll`, or `zlib`/`openssl` DLLs), and remains runnable when trailing data (e.g., an appended ZIP/APK overlay) is concatenated onto the `.exe`.
- Generated `.exe` binaries execute cleanly under Wine/Windows with output and exit codes matching `--target host`, with zero regressions on Linux `--target host` and `--target android-arm64`.

---

## FR-55 (P0): Direct `.dex` / `.apk` Input Support in `mcj aot` (`dex_reader` + Typed DEX→`ParsedClass` Lowering)

**Goal:** Accept `.dex` files and `.apk` archives (including multi-DEX `classes*.dex`) directly as inputs to `mcj aot`, eliminating external JVM-based `dex2jar` while reusing 100% of `mcj`'s existing AOT verifier, dispatch analyses, LLVM IR emitter, and `libmcj_rt.a` runtime.

**Implementation scope:**
1. **Native C++20 DEX v035–v041 binary reader (`src/dex/dex_reader.{h,cpp}`):**
   - Parse DEX header (magic `dex\n035\0`–`dex\n041\0`, endianness, checksums), `string_ids`, `type_ids`, `proto_ids`, `field_ids`, `method_ids`, `class_defs`, `class_data_item`, `code_item` (`insns`, `tries`, `encoded_catch_handler_list`), `static_values_off` (`encoded_array_item`), `call_site_ids`/`method_handles` (DEX v038+), `annotations_directory_item` (class/field/method/parameter annotations), and `debug_info_item` (`LineNumberTable` and `SourceFile`).
2. **Dalvik register type inference & lowering to `mcj::ParsedClass` (inverse of `src/dex/class_to_dex.cpp`):**
   - Implement forward dataflow type inference over untyped Dalvik virtual registers (resolving `const/4 0` ambiguity across `int`/`float`/`null`, untyped `move`/`aget`/`aput`/`if-eq`/`if-eqz`, 64-bit register pairs, and catch-block exception types).
   - Lower Dalvik instructions to typed JVM bytecode + constant pool entries inside `mcj::ParsedClass` (LLVM SROA/mem2reg removes trivial stack traffic):
     - Full standard opcode set, including `fill-array-data` / `fill-array-data-payload`, `packed-switch`, `sparse-switch`, `new-array`, `filled-new-array`, `check-cast`, `instance-of`, `monitor-enter`/`exit`, and `throw`.
     - Map DEX v038+ `invoke-custom` / `invoke-custom/range` 1:1 to JVM `0xBA` `invokedynamic` + `BootstrapMethods` (`src/native/aot_indy.cpp`).
     - Preserve class/field/method/parameter annotations (for reflection and FR-56 `--keep-annotated`) and `debug_info_item` line numbers for stack traces.
3. **Multi-DEX & APK loading in `src/native/aot_loader.cpp`:**
   - Recognize `.dex` inputs and `.apk` archives (extracting all `classes.dex`, `classes2.dex`, ... in order) alongside `.jar`/`.class` inputs with standard first-wins deduplication so framework shim JARs can be compiled together with an APK.
   - Embed non-DEX APK payloads (`AndroidManifest.xml`, `resources.arsc`, `assets/**`, `res/**`) into `AotProgram::resources` unless `--no-resources` is set (so single-file packagers like `realart` that append the APK as a trailing ZIP overlay onto the output `.exe`/ELF can skip `.rodata` duplication with `--no-resources`).

**Acceptance criteria:**
- `mcj aot` compiles single-DEX, multi-DEX, and APK inputs (including `memories` and Chromium `ContentShell.apk` DEX classes) with zero external `dex2jar`, passing `verify_aot_program` (JVMS §4.10 Pass 3).
- Round-trip fixtures compiled via `mcj dex` / `d8` (covering lambdas via `invoke-custom`, `packed`/`sparse-switch`, `fill-array-data`, annotations, exceptions, and stack-trace line numbers) produce identical output under `mcj aot <fixture.dex>` vs. JVM and `mcj aot <fixture.jar>`.

---

## FR-56 (P1): Host Framework Linking & APK Reflection / Dynamic-Loader Ergonomics (`--link-arg`, `--native-lib`, `--keep-annotated`, Soft `defineClass`)

**Goal:** Allow native host frameworks (e.g., `realart`'s `librealart_win32.a` + Win32/ANGLE/EGL system libraries) to link directly into `mcj aot` binaries, keep JNI/manifest entrypoints alive under tree-shaking, and tolerate guarded `defineClass`/`DexClassLoader` references found in real Android APKs.

**Implementation scope:**
1. **Native host linking (`src/main.cpp`, `src/native/aot_types.h`, `src/native/aot_compiler.cpp:1315-1355`):**
   - Add repeatable `--native-lib <path>` (static archives `.a`/`.lib`, object files `.o`/`.obj`, or shared libraries `.so`/`.dll`) and repeatable `--link-arg <flag>` (forwarded to the final link command, e.g., `--link-arg=-luser32 --link-arg=-lgdi32 --link-arg=-lopengl32`).
   - Preserve statically linked `Java_*` / `JNI_OnLoad` symbols from `--native-lib` inputs and ensure `mcjc_jni_resolve` discovers them without `dlopen`/`LoadLibrary` (`-rdynamic` + `RTLD_DEFAULT` on Linux; `-Wl,--export-all-symbols` + `GetModuleHandleA(nullptr)` on Windows), working identically across `--target host` and `--target windows-x86_64`.
   - Provide a clean post-init native host hook (e.g., a weak `extern "C" void mcj_host_post_init(int argc, char** argv)` called right after `mcj_program_init()` in `src/native/aot_llvm_meta.cpp:1975`, or `--no-main` emitting `mcj_aot_main(int argc, char** argv)` so the host owns `main()`/`WinMain()`) allowing the host runtime to open a self-exe trailing ZIP overlay, install the FR-57 `System.loadLibrary` hook, and call `RegisterNatives` before Java `main` runs.
2. **Annotation-driven RTA roots (`--keep-annotated <desc|name>`, repeatable, in `src/native/aot_loader.cpp` / `aot_dispatch.cpp`):**
   - Retain classes, methods, and fields annotated with matching runtime-visible or runtime-invisible annotations (e.g., `--keep-annotated=org/jni_zero/CalledByNative`, `--keep-annotated=org/chromium/base/annotations/CalledByNative`) and seed annotated methods/constructors as RTA roots + JNI/reflection-callable metadata, avoiding `--all-classes` bloat while preserving native callbacks and manifest-declared components.
3. **Soft dynamic-classloader fallback (`--allow-unsupported-define-class`, in `src/native/aot_dispatch.cpp:2770-2860` & `aot_llvm_bc.cpp`):**
   - Currently `check_forbidden_apis` (`aot_dispatch.cpp:2773-2860`) hard-aborts closed-world AOT builds whenever any reachable bytecode calls `ClassLoader.defineClass`, `MethodHandles.Lookup.defineClass`/`defineHiddenClass`, or `Unsafe.defineClass` (or APK fallback paths referencing `DexClassLoader`/`InMemoryDexClassLoader`).
   - Add opt-in `--allow-unsupported-define-class`: keep fail-closed as the default, but when enabled, emit a compile-time warning listing the sites and lower those calls to throw `java.lang.UnsupportedOperationException` at runtime if executed.

**Acceptance criteria:**
- An AOT binary linked with `--native-lib` and `--link-arg` invokes statically linked C++ `Java_*` JNI functions (and `RegisterNatives`) without external `dlopen`/`LoadLibrary`, on both Linux and Windows targets.
- Under default `--shake-methods`, an uncalled Java method annotated with `@CalledByNative` is retained when `--keep-annotated` is specified and invocable from native JNI via `GetMethodID`/`Call*Method`.
- A fixture with a guarded `ClassLoader.defineClass` / `Lookup.defineClass` branch fails by default, compiles with a warning under `--allow-unsupported-define-class`, succeeds when the branch is skipped, and throws `UnsupportedOperationException` when executed.

---

## FR-57 (P2): Android `libcore` Compatibility Additions & Native Library Load Hook in `libmcj_rt.a`

**Goal:** Add targeted Android `libcore` builtin APIs and a customizable native-library loader hook in `libmcj_rt.a` so Chromium APKs (`ContentShell.apk`, `ChromePublic.apk`) + pure-Java Android framework shims compile and run cleanly, including when a host runtime intercepts `.so` loading via a custom ELF/Bionic loader.

**Implementation scope:**
1. **`java.nio.Buffer.address` & direct-buffer interop (`src/native/runtime/mcj_rt_io.cpp:426-445,1920-1935`, `mcj_rt_builtins.def`):**
   - Expose Android/libcore `java.nio.Buffer.address` (`long` field/accessor returning `reinterpret_cast<int64_t>(mcjc_direct_buffer_address(this))` for direct buffers, `0` otherwise) consistently across `ByteBuffer.allocateDirect`, `NewDirectByteBuffer`, `GetDirectBufferAddress`, and typed buffer views (`IntBuffer`, `LongBuffer`, `FloatBuffer`, etc.).
2. **`java.io.FileDescriptor` (`getInt$` / `setInt$` / `valid` / `sync`, `src/native/runtime/mcj_rt_io.cpp`, `mcj_rt_builtins.def`):**
   - Register builtin `java/io/FileDescriptor` (currently absent from `mcj_rt_builtins.def`) with `in`/`out`/`err`, `valid()Z`, `sync()V`, Android `libcore` `getInt$()I` and `setInt$(I)V`, and `getFD()` interop on `FileInputStream`, `FileOutputStream`, and `RandomAccessFile` (required by Chromium `ParcelFileDescriptor` and IPC/shared-memory shims).
3. **Customizable `System.loadLibrary` / `System.load` & JNI symbol hook (`src/native/runtime/mcj_rt_jni.h`, `src/native/runtime/mcj_rt_jni.cpp:675-745`):**
   - Expose a C ABI registration hook in `libmcj_rt.a` (e.g., `mcj_jni_set_library_hooks(load_fn, resolve_fn)` invoked by `mcjc_jni_load_library`, `mcjc_jni_load`, and `mcjc_jni_resolve` prior to OS `dlopen`/`LoadLibraryA`, with a return convention indicating handled vs. fallback-to-OS).
   - Enables host runtimes (such as `realart`'s ELF/Bionic `.so` loader) to intercept `System.loadLibrary("chrome")` / `System.load(...)`, run `JNI_OnLoad`, and resolve `Java_*` symbols from custom-loaded libraries.
4. **On-demand `libcore` / JDK extras surfaced by Chromium 147 `ContentShell.apk` (AOT compilation & live boot audit):**
   - Without `--jdk-home` (6,323-class core build): 48 missing `java.*` methods, notably `FutureTask.<init>`, `ThreadPoolExecutor.<init>(..., ThreadFactory)`, `Executors.*(ThreadFactory)`, `Atomic*FieldUpdater`, `StringBuilder.insert`, `FileDescriptor` (`initIDs`/`getHandle`/`getAppend`/`close0`/`getInt$`/`setInt$`), `Number.*Value`, `Checksum.*`, and `Locale.*`.
   - With `--jdk-home` (7,147-class `content.browser.**` + `J.N` build): 40 reachable JDK native methods across 13 classes from 3 callers (`ProcessBuilder`/`ProcessImpl`, `java.net.Socket`/`AbstractPlainSocketImpl`/`PlainSocketImpl`/`sun.nio.ch.*`, `java.net.NetworkInterface`).
   - Live `ContentShell.apk` execution gaps (`libcontent_shell_content_view.so` booting through Blink/Skia/Viz):
     - `java.lang.reflect.Field.getLong(Object)` missing (`src/native/runtime/mcj_rt_builtins.def:2492-2494`).
     - Builtin JDK JNI `GetMethodID`/`GetStaticMethodID` returns `NULL` for `ClassLoader.loadClass`, `Class.getName`, `Collection.*`/`List.*`/`Map.*`, `Arrays.asList`, `Runnable.run`, `ByteBuffer.allocateDirect`, boxed `*Value`/`valueOf`, `Object.toString`, and builtin no-arg `<init>()V` (`ArrayList`, `HashMap`, `HashSet`, `Object`, `RuntimeException`, `Exception`, `Throwable`, `StringBuilder`).
     - `Thread.getState()` and `Thread.getDefaultUncaughtExceptionHandler()` missing.
     - `File.setReadable`/`setWritable`/`setExecutable` missing.
     - `KeyStore.load(KeyStore.LoadStoreParameter)` missing (only `load(InputStream, char[])` exists).

**Acceptance criteria:**
- Runtime tests in `tests/runtime/` verify:
  - `Buffer.address` matches `JNIEnv::GetDirectBufferAddress` for both `ByteBuffer.allocateDirect` and `NewDirectByteBuffer`.
  - `FileDescriptor.getInt$` / `setInt$` round-trip cleanly and interoperate with `FileInputStream` / `FileOutputStream`.
  - A registered custom `System.loadLibrary` + symbol hook intercepts library loads and JNI symbol resolution without invoking OS `dlopen` / `LoadLibraryA`.
- Zero missing `java.*` builtin method/field errors when AOT-compiling `ContentShell.apk` + `realart` Android framework shims.

---

## FR-58 (P0): Fix `ThreadPoolExecutor` Subclass Struct Layout & Missing Overloads (Blocks Chromium `PostTask`)

**Problem (discovered booting Chromium 147 `ContentShell.apk`):**
- `src/native/runtime/mcj_rt_builtins.def:3437` registers `java/util/concurrent/ThreadPoolExecutor` with C++ struct `"McjObj"` instead of `"McjExecutorObj"`.
- As a result, Java subclasses such as `org.chromium.base.task.ChromeThreadPoolExecutor` allocate only `sizeof(McjObj)` bytes instead of `sizeof(McjExecutorObj)`, leaving the trailing `std::mutex` and executor fields out-of-bounds/uninitialized and causing an immediate deadlock in `enqueue_task` (`std::mutex::lock()`).
- In addition, `ThreadPoolExecutor` is missing overloads required by Chromium's `PostTask` / `ChromeThreadPoolExecutor` (and standard Android/JDK callers):
  - `ThreadPoolExecutor.<init>(IIJLjava/util/concurrent/TimeUnit;Ljava/util/concurrent/BlockingQueue;Ljava/util/concurrent/ThreadFactory;)V` (6-arg ctor)
  - `ThreadPoolExecutor.<init>(IIJLjava/util/concurrent/TimeUnit;Ljava/util/concurrent/BlockingQueue;Ljava/util/concurrent/ThreadFactory;Ljava/util/concurrent/RejectedExecutionHandler;)V` (7-arg ctor)
  - `allowCoreThreadTimeOut(Z)V`
  - `getQueue()Ljava/util/concurrent/BlockingQueue;`
  - `setRejectedExecutionHandler(Ljava/util/concurrent/RejectedExecutionHandler;)V`

**Acceptance criteria:**
- Change `MCJ_BUILTIN_CLASS("java/util/concurrent/ThreadPoolExecutor", ...)` in `mcj_rt_builtins.def:3437` to use `"McjExecutorObj"` (matching `mcj_new_ThreadPoolExecutor` allocation size and field layout).
- Implement the 6-arg/7-arg constructors, `allowCoreThreadTimeOut(Z)`, `getQueue()`, and `setRejectedExecutionHandler(...)`.
- Add a runtime test defining a Java subclass `class MyPool extends ThreadPoolExecutor` with a custom `ThreadFactory`, executing submitted tasks without deadlock/memory corruption, and calling `allowCoreThreadTimeOut(true)`, `getQueue()`, and `setRejectedExecutionHandler(...)`.
