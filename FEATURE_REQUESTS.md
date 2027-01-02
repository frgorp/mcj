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
