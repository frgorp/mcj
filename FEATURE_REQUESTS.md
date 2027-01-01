# Feature Requests for `mcj`

---

## FR-8 (P0): Native AOT `d8` / `r8` Execution (SDK-Tool Phase B in `libmcj_rt.a`)

**Current status (Phase B5 + B6-A + B6-B complete):**
- **`D8` runs 100% natively** (`Hello`, `gson` **`0.34 s`** vs `1.53 s` JVM 17 = **`4.5×` faster**, bit-exact SHA-256; XL `byte-buddy` `3.62 s` @ `969 MiB` RSS at `512M` / `3.21 s` at `4G`; `core-1.13.1`, 20-JAR `memories`, `dexdump -d` OK).
- **`R8` runs 100% natively end-to-end**, including full 154-JAR `memories` (`--mcj-gc-arena=4G`, `--aot-opt=all`): improved from `399.27 s` pre-B5 → `154.42 s` → **`121.32 s`** on `b87665b` (**`409.9 s` user CPU = `−37.5%` less than JVM 17 `656.2 s`**, `vol_cs` `773k → 266k`, `dtor` `15.2 → 5.89 s`, `dexdump -f` OK `11,174 cls / 53,869 mth` bit-exact across runs), and **`125.74 → 118.70 s`** calm (`−7.04 s`, `435.8 → 412.1 s` user, `6/6` bit-exact SHA-256) with `328b4ad` (`dynamic_cast` relocations `146 → 5`, Itanium offset-0 `obj_vptr` fast paths, `ChmShard` 2-cache-line layout, seqlock `slots`/`cap` direct loads, `String` hash/equals fast path, unsynchronized lock skip, `newSetFromMap(IHM).add` `3.94×`). Follow-up GC/mark/sweep/allocator pass (`9d75ce6`: bounded-spin → `FUTEX_WAIT_PRIVATE` mark-worker parking + root pre-partitioning, `mark_bits`-before-`alloc_bits` + 16-entry circular prefetch FIFO + `McjObjArray` 8-slot prefetch, parallel arena-indexed STW sweep for `total_slabs >= 512`, incremental 128-slot lock-free `gc_rebuild_free_list_chunk`, dropped redundant 4-bitmap `memset` on virgin/`SLAB_FREE` slabs, and 64 sub-binned `large_cache` with `uint64_t` mask, keeping `MADV_HUGEPAGE` absent) cut `gc_run_mark_worker` **`3.2×`** (`8.12% -> 4.46%`), `sched_yield` `2.82% -> < 0.02%`, and `R8 mem154 4G` `sys` `2.20–2.74×`, sweep **`6.48–6.85×`**, pause `−27.1–29.7%`, and wall `−4.3–7.4%` (TSan `halt_on_error=1` `0` races, ASan `0` errors, `50/50` `byte-buddy 64M` soak `uniq_dex=1`). Beats JVM 17 wall-clock on `Hello` (`0.81 s` vs `1.93 s`), `gson` (`2.06 s` vs `5.14 s`), and `mem20` (`6.30 s` vs `10.11 s`), with `mem120` at `18.89 s`.
- **Remaining gap:** Close the remaining multi-core wall-clock gap on full 154-JAR `memories` vs quiet JVM 17 (`118.7 s` vs `70–72 s` wall, despite `−37%` lower total user CPU).

**Remaining acceptance criteria:**
- `r8 --release --min-api 26 ...` shrinks and dexes full 154-JAR `memories` end-to-end natively with `--no-java-fallback` faster than JVM `R8` (`< 70 s` wall) and passes `dexdump -f`.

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
- GC/mark/sweep/allocator pass (`9d75ce6`): futex-parked mark workers + root pre-partitioning, circular prefetch FIFO, parallel arena-indexed STW sweep, incremental 128-slot lock-free slab refill, dropped redundant virgin/`SLAB_FREE` bitmap `memset`, and 64 sub-binned `large_cache` cut `final_dex 512M` wall `−8.2%` (`30.03 -> 27.57 s`, pause `−17.4%`, sweep `2.70×`) and `final_dex 4G` pause `−27.7%` / sweep `2.50×` (`26.69 -> 25.71 s`).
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
- **Progress landed (`01dac67`, `afc31a4`, `084f65a`, `5add357`, `b016984`, `0bde6b4`, `5752316`, `9d75ce6`):**
  - **Codegen & GC (`084f65a`, `b016984`, `9d75ce6`):** closed-world no-op `<clinit>`, expanded `nothrow-frame` (`579 -> 5,040`, `8.7×`), outlined cold `vdisp` slow paths (`builtin_caches` `98 -> 219`), scaled 64-bin `GcLargeObj` cache (`min(256 MiB, arena/4)` total, `min(64 MiB, arena/8)` obj, 4,096-page chunked `mincore`, pre-STW/OOM flush), `McjString::j_compareTo` SWAR, `McjObj` `32 -> 24 B` header shrink (`monitor_bits` 4-bit tag packing + `24/40/56 B` slab classes), and futex-parked mark workers + parallel arena-indexed STW sweep + incremental lock-free slab refill (`real_10k` sweep `4.14–4.24×` faster, pause `−29.7–31.2%`, `2G` `12.08 -> 11.62 s`; `10.2k` allocation `−9.2%..−9.5%`, `chrome_java` `1.39–1.41×` vs JDK 23).
  - **Runtime heap-churn elimination (`01dac67`, `afc31a4`, `5add357`, `0bde6b4`, `5752316`):** `rt_DOS_writeUTF` stack buffer/BAOS fast path, `McjString`/`StringBuilder` SWAR + cached-hash fast reject, flat GC-managed `LinkedHashMap` (`MapMode::LINKED`), compact GC-managed small `TreeMap`/`EnumSet` (`<= 64` sorted KV array + trimmed `TreeData`, removing `OrderedData` / `std::list` / unused `std::unordered_map`), and **Wave D inline `McjString`** (`64 -> 40 B` `McjStringStorage` replacing `std::u16string`, preserving GC-leaf fast path & atomic `acquire`/`release` `hashCode` bit, tiered inline GC-slab `<= 4076` dtor-free / `malloc` `4077..32768` / inline `GcLargeObj` `> 32768`, zero-copy fast-path unpinned-source GC snapshot guard for `mcj_str_from_{mutf8,utf8,utf16}`). On a 5k-file synthetic `turbine_stw` bundle, C++ `operator new` calls dropped a further **`−73.1%`** (`1.88M -> 506k`, **`−93.3%` / `14.9×` fewer cumulative** vs pre-Wave-A `7.55M`), GC `dtor_ms` dropped **`−76.1%..−78.4%`** (`4.2–4.6×` faster), and wall improved on `5k 1G` (`10.28 -> 8.51 s`) and `10k 1G` (`14.87 -> 12.91 s`, `−148 MiB` RSS, `−1` arena).
- **Remaining gap:** `McjStringBuilder` heap spill (`~210k` of the remaining `506k` `operator new`s on 5k `turbine_stw`) and lazy cold-path `McjStackFrame` pushes to close the remaining gap vs. JDK 23 on `10k+` `CustomD8` and `5k+` `turbine_stw`.

**Remaining acceptance criteria:**
- Profile AOT `CustomD8` (`10k–39k` single-JAR classes) and AOT `turbine_stw` (`5k–12k` `.java` files) with `MCJ_GC_STATS=1` and `perf` against OpenJDK 23 to separate STW GC pause time from hot-loop codegen/runtime overhead.
- Close the large-input gap so AOT `CustomD8` matches or beats Stock JDK 23 at `10k+` classes (`<= 12.9 s`) and AOT `turbine_stw` / `McjNosTurbineWorker` matches or beats Stock JDK 23 at `5k+` `.java` files (`<= 3.9 s`).
