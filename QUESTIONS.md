# Open Design & Product Questions for `mcj`

This document tracks genuinely unresolved architectural, specification, and product questions for `mcj`. For each open question, we document the **pragmatic default** we are proceeding with so development is never blocked.

## Resolved Decisions (Already Implemented)

| Topic | Decision |
|---|---|
| **Memory management / GC** | Selectable `--gc=stw` (default stop-the-world mark-sweep GC) and `--gc=none` (lock-free TLAB + slab block allocator, 10.4× faster object alloc, zero GC tracking). |
| **ART vs. OpenJDK discrepancies** | **Prefer modern OpenJDK (17–25) semantics** on any observable divergence. |
| **North-star `mcj aot` target** | Execute Android SDK Java tools (`apksigner.jar`, `d8.jar` `D8`/`R8`) natively via cached `mcj aot` binaries (dogfooding `mcj aot` rather than reimplementing SDK tools in C++). |
| **Third-party libraries & code size** | Grab official third-party Java JARs / native C/C++ libraries (cached under `~/.cache/mcj/third_party/`, never committed to git) and compile them directly; **code duplication is explicitly OK in favor of execution speed**. |
| **Java frontend (`src/java/`)** | Keep, expand, and optimize the native C++20 `src/java/` frontend (`254/261 = 97.3%` spec pass rate) with the `javac.real` shim fallback for unsupported flags. |
| **Host NDK & JDK/SDK detection** | Android NDK LTS installed & verified; `detect_java_home()` and `detect_android_sdk()` auto-detect full JDK 17–21 and SDK 35 with zero env vars. |

---

## 1. Default AOT Optimization Level (`-O3` vs. `-O2` vs. `-O1`)

- **Question:** Should `mcj aot` keep `-O3` as its default optimization level, or switch the default to `-O2` or `-O1` for faster cold builds?
- **Context:**
  - With PCH + LOC-budgeted multi-TU splitting + per-TU `.o` caching + `ld.gold`, warm rebuilds are ~100–200 ms across all `-O` levels, and cold `-O2` vs `-O3` differ by only ~6% in compile time, while `-O1` is ~20–25% faster on cold builds at the cost of slower tight loops.
- **Pragmatic Default Proceeding Now:** Keep `-O3` as default (matches prior `mcj aot` benchmarks and maximizes execution speed of cached native tools like `apksigner`/`d8`), while allowing `-O0`/`-O1`/`-O2` explicitly.

---

## 2. Native Android SDK Tool Auto-Compilation (`d8.jar` / `R8`) & `--no-java-fallback`

- **Question:** Once `d8.jar` (`D8` / `R8`) compiles cleanly and runs natively via `mcj aot`, should `mcj build` auto-compile `d8`/`r8` on first run (one-time compile cost cached in `~/.cache/mcj/native-tools/`) or keep it opt-in via `MCJ_NATIVE_TOOLS=1`?
- **Context:**
  - `apksigner.jar` (265 classes) compiles in seconds and is auto-compiled by default (falling back cleanly to JVM on runtime gaps unless `MCJ_NO_JAVA_FALLBACK=1` / `--no-java-fallback` is set).
  - `d8.jar` (`D8` = 5,506 classes, ~163 MB generated C++) is much larger; caching it once per SDK version amortizes across all future builds.
- **Pragmatic Default Proceeding Now:** Auto-compile `apksigner` by default; keep `d8`/`r8` auto-compile gated behind `MCJ_NATIVE_TOOLS=1` until `d8.jar` cold AOT compile time is fast and its 116 missing JDK methods are implemented.

---

## 3. OpenSSL / BoringSSL for `android-arm64` Cross-Compilation

- **Question:** On Linux `host`, `mcj aot` auto-detects `/usr/include/openssl/evp.h` and links `-lcrypto` (`-DMCJ_HAS_OPENSSL=1`) to back `java.security.*` / `javax.crypto.*` (needed for native `apksigner.jar`). Should `--target android-arm64` also fetch & cross-compile official OpenSSL/BoringSSL into `~/.cache/mcj/third_party/` so ARM64 AOT binaries have full JCA crypto, or keep `MCJ_HAS_OPENSSL=0` on `android-arm64`?
- **Pragmatic Default Proceeding Now:** `MCJ_HAS_OPENSSL=1` automatically on Linux `host` when OpenSSL headers are installed; `MCJ_HAS_OPENSSL=0` on `android-arm64` until ARM64 AOT binaries require JCA crypto.

---

## 4. Closed-World Optimization vs. Dynamic Classloading & Full Reflection

- **Question:** Should `mcj aot` remain closed-world (RTA tree-shaking + static `McjClassInfo` reflection/annotation tables, throwing `UnsupportedOperationException` on `ClassLoader.defineClass` and dynamic `java.lang.reflect.Proxy`), or eventually add an embedded bytecode interpreter?
- **Context:**
  - RTA keeps real-world JARs lean (e.g., `okio-kotlin` 118/1,095 classes, `gson` 69/224, `apksigner` 265/628) while supporting `ServiceLoader`, `--keep`, `--all-classes`, reflection `Method.invoke`/`Constructor.newInstance`, and `@Retention(RUNTIME)` annotation proxies.
- **Pragmatic Default Proceeding Now:** Closed-world RTA by default with `--keep` / `--all-classes` opt-outs and static reflection/annotation tables; no embedded interpreter.

---

## 5. Multi-TU C++20 Backend vs. Direct LLVM / Cranelift for Huge JARs

- **Question:** For very large JARs like `d8.jar` (5,506 classes / 163 MB generated C++), should `mcj aot` stick with parallel multi-TU C++20 + PCH + `.o` caching, or eventually add a direct LLVM / Cranelift backend?
- **Pragmatic Default Proceeding Now:** Parallel multi-TU C++20 with LOC-budgeted sharding (including single-class method sharding & sharded dispatchers), cached PCH, per-TU `.o` disk cache, and fast linkers (`mold`/`lld`/`gold`). Re-evaluate LLVM only if `d8.jar` cold C++ compilation remains prohibitive after full `-j` parallelization.

---

## 6. Custom JNI (`ACC_NATIVE`) & Android Framework APIs (`android.*`)

- **Question:** Should `mcj aot` add a `JNIEnv` compatibility shim (`dlopen`/`dlsym`) for third-party JNI `.so` libraries and/or NDK bindings for `android.*` APIs on `--target android-arm64`?
- **Pragmatic Default Proceeding Now:** Emit `UnsatisfiedLinkError` for unmodeled native methods (using clean-room C++20 / OpenSSL implementations for JDK/Conscrypt primitives instead of JNI); revisit `JNIEnv` if a target JAR strictly requires a native `.so`.

---

## 7. Bytecode Pass 3 Verification (`StackMapTable`) vs. Runtime Checks

- **Question:** Should `mcj aot` add a full JVMS Pass 3 `StackMapTable` dataflow verifier at compile time, or continue enforcing structural checks + 100% of JVMS runtime checks?
- **Pragmatic Default Proceeding Now:** Structural classfile/bytecode safety checks at AOT time + full JVMS runtime checks (supports Java <= 6 `jsr`/`ret` through Java 25).

---

## 8. Android APK / `memories` & `mcj-javac` Follow-Ups

- **`memories` on-device smoke test:** No `adb` device/emulator is attached on this host (and no `.env` is present in `../memories`), so please verify `make apk` launch and barcode scanner on-device.
- **`memories` `make distribute` target:** Currently invokes `make apk` (debug, `versionCode=1` without `--release` or `--bump-version`). Confirm if you want `make distribute` switched to `--release --bump-version`.
- **Minor `mcj dex` parity gaps (0 hits in `memories`):** `mcj dex` does not yet emit `dalvik.annotation.{InnerClass,EnclosingClass,EnclosingMethod,Signature,MemberClasses}`, explicit `monitor-enter`/`exit` for non-native `ACC_SYNCHRONIZED` methods, or `boolean[]` `aget-boolean`/`aput-boolean`.
- **`mcj-javac` (`src/java/`) tradeoffs:**
  - Defaults to classfile **v49.0** (auto-bumping to v52/v55 with `StackMapTable` for interface `default`/`static`/`private` methods) for speed & DEX simplicity; reflective `Class.isRecord()`/`isSealed()` on HotSpot would require bumping to v60/v61 (or an opt-in `--release`/`-target`).
  - Lambdas & string concatenation stay DEX-ready (synthetic `$$Lambda$N` + `StringBuilder`, no `invokedynamic`), trading off 3 `indy`-reflection spec tests.
  - External `@Retention` uses a curated lookup table because `ClassSummary` in `src/classpath/` does not yet index annotations into `.mcjidx`.
