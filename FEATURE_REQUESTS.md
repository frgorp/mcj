# Feature Requests for `mcj`

---

## FR-8 (P0): Native AOT `d8` / `r8` Execution (SDK-Tool Phase B in `libmcj_rt.a`)

**Current status (Phase B4 complete):**
- **`D8` runs 100% natively** (`Hello`, `gson` `0.80 s` vs `1.41 s` JVM = `1.76×` faster, bit-exact SHA-256, `core-1.13.1`, 20-JAR `memories`, `dexdump -d` OK).
- **`R8` runs natively & crash-free** (`32/32` STW O3 stress + `12/12` ASan+UBSan bit-exact) with `--mcj-gc-arena=4G` on `Hello` (`1.39 s` vs `2.05 s` JVM), `core-1.13.1`, `gson` (`5.58 s`), `mem20` (`17.73 s`), and `mem120` (`46.01 s`, `0.89 s` pause).
- **Remaining gap:** Full 154-JAR `memories` `R8` stays memory-bounded at **`6.82 GiB` RSS** (`<0.5×` JVM `13.57 GB`, 0 crashes) but still hits `timeout 420` — gated on Phase B5 compiler-side `vdisp` devirtualization/IC + `McjStackFrame` elision + runtime inline/trivial `McjObjArray` storage.

**Remaining acceptance criteria:**
- `r8 --release --min-api 26 ...` shrinks and dexes full 154-JAR `memories` end-to-end natively with `--no-java-fallback` cleanly within budget (faster than JVM `R8`) and passes `dexdump -f`.
