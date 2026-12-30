# Open Design & Product Questions for `mcj`

This document tracks genuinely unresolved architectural, specification, and product questions for `mcj`. For each open question, we document the **pragmatic default** we are proceeding with so development is never blocked.

## Resolved Decisions (Already Implemented)

| Topic | Decision |
|---|---|
| **AOT compiler backend (former Q5)** | **100% pure Clang/LLVM IR (`.ll`)** — emits opaque-pointer LLVM IR directly from JVM bytecode, dispatchers, lambdas, annotations, and class metadata (`McjClassInfo`/`McjObjHooks`), compiled in parallel via `clang -c -x ir` + cached `libmcj_rt.a`. The legacy C++20 AOT backend has been deleted completely (`-3,265` LOC). |
| **Default AOT optimization level (former Q1)** | **Keep `-O3`** as the default optimization level (maximizes execution speed of cached native tools; `d8.jar` compiles at `-O3` in ~11.4 s warm-rt / 65 MB ELF). |
| **Auto-compiling SDK tools `d8`/`r8` (former Q2)** | **Auto-build `apksigner`, `d8`, and `r8` by default** (cached in `~/.cache/mcj/native-tools/` or `MCJ_NATIVE_TOOLS_DIR`, with `MCJ_NATIVE_TOOLS=0` escape hatch and `.fail` sidecar fallback). |
| **On-demand third-party dependencies (former Q3)** | **Fetch and build third-party C/C++ dependencies on demand when referenced** (e.g. OpenSSL `libcrypto` for `host` if system headers are missing and for `android-arm64` cross-compilation, verified by SHA-256 and cached under `~/.cache/mcj/third_party/`) with **zero unnecessary CLI flags**. |
| **Closed-world dynamic classloading/proxy refusal (former Q4)** | **Refuse to compile at AOT time** with a clear diagnostic naming the caller and forbidden callee whenever RTA-reachable bytecode invokes `ClassLoader.defineClass`, `SecureClassLoader.defineClass`, `MethodHandles.Lookup.defineClass`/`defineHiddenClass`, `Unsafe.defineClass`/`defineAnonymousClass`, or `Proxy.newProxyInstance`/`getProxyClass` (0 false positives across all 276 spec tests, 15 `real-jars`, `apksigner.jar`, and `d8.jar`). |
| **Bytecode Pass 3 verification (`StackMapTable`)** | **Enforced at AOT compile time** via `src/native/aot_verifier.{h,cpp}` (single-pass JVMS §4.10.1 `StackMapTable` checking for v51+, v50 fallback, and v≤49 Kildall type inference including `jsr`/`ret`, parallelized with `parallel_for`, ~48 ms on `d8.jar`'s 36,373 methods, 0 runtime overhead, 0 false positives across all 276 spec tests, 26 `real-jars`, `apksigner.jar`, `d8.jar`, and `java.base.jmod`). |
| **Target workload & sealed-world model** | `mcj aot` targets **short-lived CLI / build-tool applications** (not long-running servers) under a **strictly sealed (closed) world**: prioritizes startup speed, throughput, and simplicity via simple stop-the-world conservative GC (`--gc=stw`) or no-GC bump-pointer allocation (`--gc=none`) with no JIT/deopt tiering, and forbids runtime type generation / dynamic classloading. |
| **Memory management / GC** | Selectable `--gc=stw` (default stop-the-world conservative mark-sweep GC) and `--gc=none` (lock-free TLAB + slab block allocator). |
| **ART vs. OpenJDK discrepancies** | **Prefer modern OpenJDK (17–25) semantics** on any observable divergence. |
| **North-star `mcj aot` target** | Execute Android SDK Java tools (`apksigner.jar`, `d8.jar` `D8`/`R8`) natively via cached `mcj aot` binaries (dogfooding `mcj aot` rather than reimplementing SDK tools in C++). |
| **Third-party libraries & code size** | Grab official third-party Java JARs / native C/C++ libraries (cached locally under `~/.cache/mcj/`, never committed to git) and compile them directly; **code duplication is explicitly OK in favor of execution speed**. |
| **Java frontend (`src/java/`)** | Keep, expand, and optimize the native C++20 `src/java/` frontend (`254/261 = 97.3%` spec pass rate) with the `javac.real` shim fallback for unsupported flags. |
| **Kotlin K2 acceleration (`mcj-nos`)** | Removed native C++ `kt_frontend` (`-3,049` LOC) and kept `src/java/` for Java + 100% Kotlin K2 accelerated by `mcj-nos` (`src/nos/`), a clean-room rootless Linux `x86_64` stock-OpenJDK v3 checkpoint/restore zygote (zero CRaC, zero persistent background daemons, scrubbed env, `ST_NOEXEC` fail-closed, heap-compacted `ParallelGC 10/20`, **eager 4-worker `pread64` restore** to avoid COW minor-fault overhead & first-`PROT_EXEC`-`mmap` stalls: `70.7 ms` median / `78.3 ms` first pure restore and 12.5% faster K2 edits vs lazy `MAP_PRIVATE`, `MCJ_NOS=0` escape hatch). |
| **Host NDK & JDK/SDK detection** | Android NDK LTS installed & verified; `detect_java_home()` and `detect_android_sdk()` auto-detect full JDK 17–21 and SDK 35 with zero env vars. |

---

## 1. Custom JNI (`ACC_NATIVE`) & Android Framework APIs (`android.*`)

- **Question:** Should `mcj aot` add a `JNIEnv` compatibility shim (`dlopen`/`dlsym`) for third-party JNI `.so` libraries and/or NDK bindings for `android.*` APIs on `--target android-arm64`?
- **Pragmatic Default Proceeding Now:** Emit `UnsatisfiedLinkError` for unmodeled native methods (using clean-room C++20 / OpenSSL implementations for JDK/Conscrypt primitives instead of JNI); revisit `JNIEnv` if a target JAR strictly requires a native `.so`.

---

## 2. Kotlin K2 Open Tradeoffs

- **Kotlin 2.0.21 `-Xbackend-threads=0` metadata determinism (`MCJ_K2_BACKEND_THREADS`):** Defaulting to `-Xbackend-threads=0` cuts clean `memories` K2 compilation by **-8.20 s** (`37.57 s -> 29.37 s`) with zero bytecode diffs (`dexdump -f` and `mcj test` pass), **but** on many-core hosts Kotlin 2.0.21's backend intermittently drops 1–2 `JvmPropertySignature.field` entries (`-3` to `-7` B) inside `@kotlin.Metadata.d1` on 0–3 of 1,702 classes even with `MCJ_NOS=0` (`MCJ_K2_BACKEND_THREADS=4` saw 0 diffs and `-5.64 s`; `MCJ_K2_BACKEND_THREADS=1` is 100% bit-exact). **Question:** Keep `0` as the default (with `MCJ_K2_BACKEND_THREADS=1` for bit-exact builds), or default to `4` (or `1` on `--release` builds) on Kotlin 2.0.x?
  - *Pragmatic Default Proceeding Now:* Default to `0` (`MCJ_K2_BACKEND_THREADS` overrides anytime).

---

## 3. Android APK / `memories` & `mcj-javac` Follow-Ups

- **`memories` emulator verification & `make distribute`:** Both `mcj` debug (**`38.96 MiB`** all ABIs / **`24.12 MiB`** `arm64-v8a` with native C++ multi-DEX pre-dexing — zero `d8` / zero JVM for debug APKs!) and `mcj` release (`24.98 MiB` all ABIs / **`10.13 MiB`** `arm64-v8a`, R8 + resource shrinking) APKs have been verified end-to-end on a live Android 16 (`x86_64`) emulator (0 hard/soft/app-lock `dex2oat` errors, clean Material 3 UI render, cold start **`1,863 ms`** debug / **`1,340 ms`** release vs Gradle debug `2,495 ms`). `memories` `make distribute` still invokes debug `make apk` (`versionCode=1` without `--release` or `--bump-version`) — confirm if you want `make distribute` switched to `--release --bump-version`, and test device-only features (camera barcode scanner + `.env` API keys) on a physical device.
- **Minor `mcj dex` parity gap (0 hits in `memories`):** `mcj dex` does not yet emit `dalvik.annotation.{InnerClass,EnclosingClass,EnclosingMethod,Signature,MemberClasses}`. (Explicit `monitor-enter`/`exit` for non-native `ACC_SYNCHRONIZED` methods, `boolean[]` `aget-boolean`/`aput-boolean`, multi-DEX v035/v037 splitting, `invokedynamic` `LambdaMetafactory`/`StringConcatFactory`, `multianewarray`, and Java 11+ nestmate private calls are now all implemented and verified on ART.)
- **`mcj-javac` (`src/java/`) tradeoffs:**
  - Defaults to classfile **v49.0** (auto-bumping to v52/v55 with `StackMapTable` for interface `default`/`static`/`private` methods) for speed & DEX simplicity; reflective `Class.isRecord()`/`isSealed()` on HotSpot would require bumping to v60/v61 (or an opt-in `--release`/`-target`).
  - Lambdas & string concatenation stay DEX-ready (synthetic `$$Lambda$N` + `StringBuilder`, no `invokedynamic`), trading off 3 `indy`-reflection spec tests.
  - External `@Retention` uses a curated lookup table because `ClassSummary` in `src/classpath/` does not yet index annotations into `.mcjidx`.
