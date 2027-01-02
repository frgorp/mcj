# Feature Requests for `mcj`

---

## FR-8 (P0): Native AOT `d8` / `r8` Execution (SDK-Tool Phase B in `libmcj_rt.a`)

**Current status (Phase B5 + B6-A + B6-B complete):**
- **`D8` runs 100% natively** (`Hello`, `gson` **`0.34 s`** vs `1.53 s` JVM 17 = **`4.5×` faster**, bit-exact SHA-256; XL `byte-buddy` `3.62 s` @ `969 MiB` RSS at `512M` / `3.21 s` at `4G`; `core-1.13.1`, 20-JAR `memories`, `dexdump -d` OK; `chrome_java` **`2.36 s`** vs `4.01 s` JDK 23 = **`1.70×`**, `1,033`-JAR `final_dex` `4G` **`18.48 s`** [best `18.47 s`, `RSS 5.84 GiB` `−10.9%`] vs `20.27 s` JDK 23 = **`1.10×`**, `10/10` bit-exact; `10.2k`-class `real_10k` `2G` **`7.22 s`** [best `7.18 s`, `RSS 2.80 GiB` `−24.8%`] vs `8.73 s` JDK 23 = **`1.21×`**; standalone `turbine 5k 1G` **`5.98 s`** [best `5.88 s`, `RSS 2.38 GiB` `−15.5%`] — FR-41 & FR-44 closed).
- **`R8` runs 100% natively end-to-end**, including full 154-JAR `memories` (`--mcj-gc-arena=4G..8G`, `--aot-opt=all`): improved from `399.27 s` pre-B5 → `154.42 s` → **`121.32 s`** (`b87665b`) → **`112.18 s`** (`5f42a0c`) → **`84.68 s`** (`bafb7e6`) → **`83.10 s`** (`b0785a2` `4G`, `RSS 7.27 GiB` `−30.1%`, `2` arenas) → **`81.36 s`** (`dfbf6f9` `8G`) → **`80.53 s`** mean at `8G` (best **`80.20 s`**, `4G` `83.33 s`, zero regression vs `4716307` `80.54 s`, `dtor 836 ms`) on `f3e9250` → **`78.62 s`** mean at `8G` (best **`78.16 s`**) on **`2aeb793`** (**`−49.1%`** vs `154.42 s` ref, **`−1.91 s`** vs `f3e9250`, **`+6.33 s` (`1.09×`)** vs interleaved JDK 17 `72.29 s`), with **`26` cycles**, pause **`2.45 s`**, `2` arenas, `RSS 10.64 GiB`, user CPU **`249.27 s`** (**`−62.5%`** vs JDK 17 `665.09 s`), `r8_aot` binary **`111.82 MB`** (`−1.41 MB`), and `4G` **`80.99 s`** mean (best **`80.43 s`**, `−2.34 s` vs `f3e9250`, `RSS 7.04 GiB` — faster at `4G` than `dfbf6f9` was at `8G`; `vol_cs −14.8%`), `6/6` deterministic AOT SHA-256 + `dexdump -c/-d` PASS + `dexdump -f` 100% identical across all 6 tables (`39,745` str / `12,866` type / `13,168` proto / `40,909` field / `53,869` mth / `11,174` cls). Key wins stacked through `dfbf6f9`: `dynamic_cast` elimination + Itanium offset-0 `obj_vptr` fast paths (`328b4ad`), futex-parked mark workers + parallel arena-indexed STW sweep + 64-bin `large_cache` (`9d75ce6`, `MADV_HUGEPAGE` absent), `lazy-frame` (`c2b9ff1`), `mcjc_checkcast`/`mcjc_instanceof` `432/464 -> 32 B` shrink (`1e291ef`), `inline-fast-ops` (`0b93aad`), widened sealed-hierarchy & `IndyLambda` devirt (`056c320`), `McjMapImpl` + push-free `rt_List_get` (`3479b77`), `rt_String_*`/`rt_SB_*` devirt + 128 B inline STW `mcj_new_String()` tail (`6beab66`), `kPfLen 16 -> 2` + ascending FIFO `gc_rebuild_free_list` (`e74e9cf`), dtor-free `GcObjBuf` (`19b4c9d`), opt-in `unwind-frames` (`d4e194d`), GC-leaf `McjListVec::backing_` (`c5776be`), two-pass `vdisp`-hub guards + `clinit_covered_by` + 16-slot mixed `vdisp` cache (`c479e3c`), outlined collection/map fast paths + TLS user-list caches (`4f99832`), leaf STW alloc fast paths + TLS `mcj_find_class_info_exact` cache (`6a59d4f`), bounded builtin-backed `vdisp`-hub splitting (`a195961`), `IHM`/`CHM` set & map fast paths + null-guarded `v.visit()` (`7873e2e`), partial-slab slack + `gc_soft_threshold` + `free_slabs` reserve + contiguous-word `gc_rebuild_free_list` + slim `ParMarkVisitor` (`c5ea425`), R8 hot-IR optimization (`18721c0`: `byte[]`/`boolean[]` dataflow `arrz 733 -> 0`, `willreturn` on `emit_gc_keep_*` + `elems.ptr` LICM, builtin-interface CID-bitset `checkcast`/`instanceof`, direct `MCJ_CLS_ARR_{OBJECT,STRING}` & 1-D array casts, `hashCode`/`equals` split), `rt_Map_getOrDefault` + sharded `CHM`/`IHM`/`flat_rehash` fast paths (`f943ca7`), and ascending bitmap-run `gc_refill_dirty_slab_tls` + thin `mcj_gc_alloc_slow` (`c7b55f7`). Follow-up commits through `2aeb793` landed call-site `notail call ... noinline` on split-vdisp edges + removing fn-level `noinline` (`683d521`), leaf TLS `mcj_alloc_map_fast` + chunked 3-way `RbTreeMap` + `McjFastIter::j_next` polish (`38a7448`), sub-word & cross-word contiguous bump runs in `gc_refill_dirty_slab_tls` (`e16a84d`), bounded `Future.get` caller spin + worker spin tuning (`ceb49d5`), `IdentLock` + `try_identity_lookup_once` + `mcj_alloc_flat_bytes` + leaf TLS alloc + lock-free `IdentityHashMap` snapshot iter (`eff5d35`), and inline dead `getClass`/`Objects.requireNonNull` + exact `checkcast` `unreachable` + `preserve_most` inline stack guard + `g_abs_coll_cache` (`c414cd4`), dropping `pthread_mutex_lock` samples `0.63% → 0.24%` (`−60.5%`) and clearing 7 symbols out of top 20. Beats JVM 17 wall-clock on `Hello` (`0.81 s` vs `1.93 s`), `gson` (`2.06 s` vs `5.14 s`), and `mem20` (`6.30 s` vs `10.11 s`), with `mem120` at `18.89 s`.
- **Stacked FR-52 + allocation milestone (`d49131f`):** Combined `b92455b` (`McjSingletonListObj` `32 B` / `McjListBase` `96 B` / `McjMapBase` `112 B` / dtor-free `McjSbBuf`), `d86e2f0` (FR-52 Phase 1b capturing-lambda and container-local EA), `cf7a30b` (FR-52 Phase 1c-a stack `McjFastIter` + fused map-view iterators), and `d49131f` (inline TLS fast-path alloc for 24-48 B plain objects): `r8_aot` **`108.83 MB`** (`-2.94 MB` vs `29c8278`), `alloc_MB` **`179.0 -> 140.1 GB`** (`-38.9 GB` / `-21.7%`, `-22.6 GB` from EA), **`20`** GC cycles at `8G` (`-7`) / **`41`** at `4G` (`-11`), `dtor 616.9 ms` (`-30.9%`), quiet-half `8G` **`78.34 s`** vs interleaved JDK 17 `75.57 s` (`+2.77 s` / `1.037x`, down from `+6.33 s` on `2aeb793`), `4G` `81.50 s` (`RSS 7.22 GiB`), user CPU **`239.4 s`** (`-66.6%` vs JDK 17 `717.6 s`), `6/6` AOT bit-exact `4835fc44...` + `dexdump -c/-d/-f` 100% identical across all 6 tables (`39,745` str / `12,866` type / `13,168` proto / `40,909` field / `53,869` mth / `11,174` cls). (FR-52 closed after `e4527ee`, `d86e2f0`, `cf7a30b`, `03cfe84` met all acceptance criteria.)
- **Follow-up milestone (`ecb7c25`):** Added `e3efa43` (map/set/CHM futex-spin hot paths), `03cfe84` (stack-iterator exit unpin under STW GC), and `ecb7c25` (direct builtin-CID fast path in hot `vdisp` thunks): new all-time low user CPU **`234.78 s`** (`-66.6%` vs JDK 17 `702.34 s`), first sub-80s `4G` run **`79.96 s`** (`pause 3,753.8 ms`, `dtor 626.3 ms`, `RSS 7.30 GiB`, `41` cycles), `8G` best **`78.46 s`** (`83.46 s` mean; `pause` down to **`2,099.8 ms`**, `20` cycles) under elevated external host background load (`idle 74.5-87.0%`, interleaved JDK 17 `72.72-77.53 s`), `r8_aot_all` **`109.56 MB`** (`-2.22 MB` vs `29c8278`), `alloc_MB` **`140.1 GB`**, `4/4` AOT bit-exact `4835fc44...`, and `dexdump -c/-d/-f` 100% identical across all 6 tables. Peak `live_MB` is lower than `NOEA` (`1,397 MB` vs `1,408 MB`); last-cycle `live_MB` is `~751 MB` due to retention from a still-active outer frame in the final 3 cycles (not a leak).
- **Remaining gap:** Run a dead-quiet `R8 mem154` re-run on `ecb7c25` to measure true idle wall time toward the `< 70 s` target (and close the remaining multi-core wall gap vs interleaved JDK 17: `+2.77 s` quiet-half on `d49131f`, `+5.74 s` best under elevated load on `ecb7c25`, `+6.33 s` dead-quiet on `2aeb793`).

**Remaining acceptance criteria:**
- `r8 --release --min-api 26 ...` shrinks and dexes full 154-JAR `memories` end-to-end natively with `--no-java-fallback` faster than JVM `R8` (`< 70 s` wall) and passes `dexdump -f`.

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

**Live test note (`c776119`):**
- `realart build HelloRealArt.apk -o /tmp/win_smoke/HelloRealArt.exe --target windows-x86_64` loaded `507/4824` classes, auto-built/cached static `zlib 1.3.1` + `OpenSSL 3.5.10`, and compiled all `libmcj_rt_llvm_windows-x86_64_O2_gcstw_*.a` + app LLVM IR COFF `.obj`s cleanly via Clang SEH.
- Sole final link error (zero other undefined symbols): `291× undefined reference to std::__once_callable` and `290× undefined reference to std::__once_call` (plus `.rdata$_ZTSSt9exception` duplicate section size warnings from `ld.bfd`).
- **Fixed in `9923d9f`:** auto-detects MinGW `libstdc++.a` emulated TLS (`__emutls_v._ZSt11__once_call`) and passes `-femulated-tls` across `libmcj_rt.a`, IR compilation, and linking (keeping native-TLS sysroots unchanged). FR-54 remains open pending `tests/aot_windows/test_win64_cross.sh` and external Wine/Windows execution.

**Live test note (`d7e6ade`):**
- `realart build HelloRealArt.apk -o /tmp/win_smoke/HelloRealArt.exe --target windows-x86_64` **PASSED** (`PE32+ x86-64`, `17,644,911` B, OS-only DLLs: `ADVAPI32`, `CRYPT32`, `KERNEL32`, `msvcrt`, `USER32`, `WS2_32`, valid trailing APK ZIP overlay).
- `ContentShell.exe` compiled 100% of `43,023` classes to COFF with zero undefined symbols; sole link error: `x86_64-w64-mingw32-ld.bfd: error: export ordinal too large: 151916` (PE32+ export table hard cap is `65,535`, triggered by `-Wl,--export-all-symbols`).
- Suggested fix: omit `--export-all-symbols` for Windows executables or emit a selective `.def` / `__declspec(dllexport)` exporting only `Java_*` / `JNI_*` / `mcj_*`.
- **Regression test (`135bdee`):** `tests/aot_windows/test_win64_cross.sh` landed and passed bare (`12/12` PE32+ binaries; SEH, IR, Win64 JNI narrow ABI, static `zlib`, OS-only DLL imports, and trailing ZIP overlay verified).
- **Export-ordinal cap fixed (`a08fb80`):** replaced `-Wl,--export-all-symbols` on `windows-x86_64` with selective `.def` exports (`mcj_aot_main` for `--shared`/`--no-main`, `mcj_jni_set_library_hooks` when JNI is active with `--shared` or `--native-lib`, and defined `Java_*` / `JNI_On{Load,Unload}*` symbols from non-shared `--native-lib` inputs, with a `65,535` export-count guard). Only external Wine/Windows runtime execution remains to close FR-54.

---

## FR-57 (P2): Android `libcore` Compatibility Additions & Native Library Load Hook in `libmcj_rt.a`

**Current status:** Parts 1 (`Buffer.address`), 2 (`FileDescriptor`), 3 (`mcj_jni_set_library_hooks` + builtin JDK JNI `GetMethodID`/`<init>()V`), part 4 live-boot bullets (`cd0b4b7`, `8eb7edc`, incl. `Thread.setDefaultUncaughtExceptionHandler`), the 0-hook part 4 builtins batch (`d61c078`: `Number.<init>`, `ThreadPoolExecutor.getActiveCount`, `StringBuilder.insert`, `Locale`/`Locale$Builder`, non-scheduled `Executors`, and `Atomic*FieldUpdater`), the RTA `invokespecial` `ACC_SUPER` pruning fix (`bed1c66`), the Chrome 147 0-hook builtins batch (`a3346ef`, `f9c9779`: `FileOutputStream.getChannel`, `Security.{get,set}Property`, `String.chars`, `Field.setBoolean`, `DecimalFormatSymbols`, `SecureRandom`, `KeyPair`/`KeyPairGenerator`, and `Executor.execute`), and the 2-hook follow-up (`55df288`: `RunnableFuture`, `FutureTask`, `FilenameFilter`, and `File.{list,listFiles}(FilenameFilter)`) landed. All named `ChromePublic.apk` 147 follow-ups and the RTA `invokespecial` fix are now landed; only remaining optional on-demand part 4 audit items are pending (e.g., `ScheduledExecutorService` factories and optional `ProcessBuilder`/`Socket`/`NetworkInterface` native-method shadows).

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
   - Live `ChromePublic.apk` (147) & Milestone 5 follow-ups:
     - Missing/compat-shimmed JDK APIs: `File.listFiles(FilenameFilter)`, `FileOutputStream.getChannel()`, `Security.getProperty`, `String.chars()`, `KeyPairGenerator`, `SecureRandom`, `DecimalFormatSymbols`, `Field.setBoolean`, and `Thread.setDefaultUncaughtExceptionHandler` (plus `FutureTask` above).
     - `mcj --shake-methods` RTA edge case: `invokespecial super.foo()` targets on uninstantiated stub superclasses (e.g., `android.widget.AbsSeekBar.drawableStateChanged()`, `AbsListView.{drawableStateChanged,onInterceptTouchEvent}`) can be pruned unless the superclass is explicitly `--keep`-ed.

**Acceptance criteria:**
- Runtime tests in `tests/runtime/` verify:
  - `Buffer.address` matches `JNIEnv::GetDirectBufferAddress` for both `ByteBuffer.allocateDirect` and `NewDirectByteBuffer`.
  - `FileDescriptor.getInt$` / `setInt$` round-trip cleanly and interoperate with `FileInputStream` / `FileOutputStream`.
  - A registered custom `System.loadLibrary` + symbol hook intercepts library loads and JNI symbol resolution without invoking OS `dlopen` / `LoadLibraryA`.
- Zero missing `java.*` builtin method/field errors when AOT-compiling `ContentShell.apk` + `realart` Android framework shims.

---

## FR-64 (P1): Bundled/mmapped Classpath Super-Index & Persistent `ClasspathIndex` Mode

**Context (live Chromium 147 Java compile probe via `@argfile`, `--no-android --no-java-fallback --stats`):**
Both production and test classes compiled cleanly on the first try (`rc=0`, zero errors) against full 918–1,080 JAR classpaths (`58k–125k` classes):
- `OmahaServiceStartDelayer.java` (`918` jars, `58,672` classes → `3` `.class`): cold `3,539 ms` (`cp=3,268 ms`), warm **`903.6 ms` wall** (`cp=720.33 ms`, **`parse=0.29 ms`, `sema=0.22 ms`, `emit=1.26 ms`** — **`1.77 ms` actual compile!**).
- `OmahaServiceStartDelayerTest.java` (`1,080` jars, `124,604` classes → `1` `.class`): cold `2,138 ms` (`cp=1,714 ms`), warm **`1,430.5 ms` wall** (`cp=1,108.35 ms`, **`parse=0.23 ms`, `sema=0.71 ms`, `emit=0.39 ms`** — **`1.33 ms` actual compile!**).

**Problem:** **`99.5–99.7%`** of warm single-file compile time is spent opening, reading, and deserializing `918–1,080` separate `.mcjidx` files on every invocation (`720–1,108 ms` vs `1.33–1.77 ms` of compilation).

**Proposed Design:**
1. Add a content-keyed, `mmap`-able bundled classpath super-index (e.g. `--super-index` or automatic cache keyed on the sorted `(path, size, mtime)` / SHA-256 list of JARs in `-cp`) so warm invocations open **1** file instead of `~1,000` separate `.mcjidx` files.
2. Optionally expose a stateless worker loop (compatible with `mcj-nos pool --exec`) keeping `ClasspathIndex` hot in RAM across incremental edits.

**Acceptance criteria:**
- Warm single-file compile against a `~1,000`-JAR (`~125k`-class) classpath drops from `720–1,430 ms` to `< 100 ms` (with identical `.class` outputs and automatic invalidation when any JAR changes).

---

## FR-65 (P1): Cooperative `mcj-nos` Checkpoint/Restore Wrapper for JUnit 4 + Robolectric Runners

**Problem:** Stock JUnit 4 / Robolectric CLI runners (such as Chromium's `org.chromium.testing.local.JunitTestMain`) parse arguments once, run the test suite, and exit immediately with no `--wait-stdin` ready-marker loop. As a result, `mcj-nos checkpoint --wait-stdin` cannot warm the JVM + Robolectric `Sandbox` + `android-all-instrumented` once and restore across repeated test edits without modifying the target repository's Java runner.

**Proposed Design:**
1. Ship a reusable generic JVM wrapper class (e.g., `runner/McjNosJunitWrapper.java`) that pre-loads the shared classpath + Robolectric SDK/sandbox dependencies, prints the ready marker and waits on stdin for the real target main class + test args (plus optional overlay `.class`/`.jar` path to prepend via a child `URLClassLoader`), and executes the target runner cleanly on restore.
2. Document the exact `mcj-nos checkpoint` / `mcj-nos restore` invocation for drop-in Robolectric JUnit acceleration.

**Acceptance criteria:**
- Running a 6-test Robolectric test class through the wrapper under `mcj-nos restore` reproduces exact pass/fail counts while cutting cold JVM + Robolectric startup (`~8.3 s`) down to `< 2 s` per edit cycle (with updated `.class`/`.jar` overlays taking effect immediately).

---

## FR-66 (P1): Lift Hardcoded 1,020 FD Limit in `mcj-nos` Checkpoint/Restore

**Problem:** Running `mcj-nos checkpoint` with `McjNosJunitWrapper` (`FR-65`) on a real `1,285`-JAR Robolectric classpath (`chrome_junit_tests`) reached `MCJ_NOS_READY` in **`0.686 s`**, then failed immediately at checkpoint with:
```text
mcj-nos: unsupported high descriptor: 1020
```
caused by `require(num < 1020, "unsupported high descriptor: " + name);` in `src/nos/checkpoint.cpp:96`. Large Android/Chromium JUnit suites routinely keep `1,000–2,000` JAR file descriptors open after classloading.

**Proposed Design:**
1. Raise or make dynamic the open-fd table limit in `src/nos/checkpoint.cpp`, `src/nos/image.h`, and the restore stub (`src/nos/blob.cpp` / `main.cpp`) so `>= 4,096` (or dynamically sized) open descriptors round-trip cleanly across checkpoint/restore.
2. Add a regression test in `tests/nos/` opening `>= 1,100` descriptors (e.g., JARs or read-only files) before `mcj-nos checkpoint` and verifying all descriptors remain valid after `mcj-nos restore`.

**Acceptance criteria:**
- `mcj-nos checkpoint` and `mcj-nos restore` succeed cleanly with `>= 1,285` open JAR file descriptors (zero `unsupported high descriptor` error).

---

## FR-62 (P1): `mcj aot --no-link` (Unlinked `-fPIC -femulated-tls` `.o`s + Shared `libmcj_rt.so`)

**Goal:** Enable running `mcj`-compiled Java/Android apps (e.g., `realart` + `ChromePublic.apk`, `ContentShell.apk`, `HelloRealArt.apk`) under `llvmvm` with zero per-app link step and no 584 MB linked binary.

**Implementation scope:**
1. **`--no-link` driver option (`src/native/aot_compiler.cpp`, `src/native/aot_types.h`, `src/main.cpp`):**
   - Emit per-module relocatable `.o` files compiled with `-fPIC -femulated-tls`, and skip the final executable link.
   - Include `-fPIC -femulated-tls` in the object cache key so cached linked-mode `.o` files are not reused incompatibly.
2. **Matching shared runtime `libmcj_rt.so` (`ensure_runtime_static_lib` in `src/native/aot_compiler.cpp`):**
   - Build and cache a matching `-fPIC -shared` `libmcj_rt.so` with the exact same GC, OpenSSL, and proxy compile defines as the emitted app objects.
   - Note: `mcj`'s existing runtime `.a` and `--aot-opt=all` IR cannot currently be used directly under `llvmvm` (libstdc++ `std::call_once` TLS and `mcj_tl_stack_limit`/`g_mcj_gc_tls` direct TLS reads).
3. **Manifest metadata output:**
   - Emit a small JSON manifest listing the emitted object files, `libmcj_rt.so` path, and required system libraries (e.g., `-lz -lcrypto`).

**Acceptance criteria:**
- `mcj aot --no-link` produces `-fPIC -femulated-tls` `.o` files, a matching `libmcj_rt.so`, and the JSON manifest without running the per-app link.
- The emitted `.o`s + `libmcj_rt.so` index and run cleanly under `llvmvm` (verified on `HelloRealArt` / `ChromePublic`).

---

## FR-63 (P2): Lazy or Table-Driven Class Registration (`mcj_program_init`)

**Goal:** Eliminate the `~6 s` pre-`main` startup overhead observed when running large `mcj`-compiled apps (e.g., `ChromePublic.apk`: 18,345 classes across 292 modules) under `llvmvm`.

**Problem:**
- `mcj_program_init` eagerly invokes all 18,345 `mcj_init_cls_*` functions before `RealArtLauncher.main`, touching 258 of 292 modules and defeating `llvmvm`'s lazy module loading (`5.8–6.0 s` before APK mount vs. `0.13–0.31 s` native; `8.7–9.2 s` total launch vs. `2.7 s` native).

**Implementation scope:**
1. Profile `mcj_program_init` under `llvmvm` to confirm the exact module-loading breakdown.
2. Replace eager `mcj_init_cls_*` calls with lazy or table-driven class registration so startup only materializes classes actually needed before `main()`.

**Acceptance criteria:**
- Significant reduction in pre-`main` module materializations and time-to-APK-mount for `ChromePublic.apk` under `llvmvm` (targeting near-native cold startup), with zero regressions in native linked builds.
