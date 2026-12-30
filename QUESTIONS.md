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

- **Question:** `apksigner.jar` now compiles in **1.56 s** and runs **100% natively** in `mcj build --apk` (898 ms hot repack + zipalign + native sign with `--no-java-fallback`, 2–7× faster than JVM). Once `d8.jar` (`D8` / `R8`) runtime stdlib (Phase B) is also complete, should `mcj build` auto-compile `d8`/`r8` on first run (one-time ~37 s compile cached in `~/.cache/mcj/native-tools/`) or keep it opt-in via `MCJ_NATIVE_TOOLS=1`?
- **Context:**
  - `apksigner.jar` (265/628 classes, 5.7 MB ELF) is auto-compiled and cached by default (legacy v1-only native *verify* still needs `Field.getGenericType()` `ParameterizedType` metadata; v1/v2/v3/v4 signing and v2/v3/v4 verification all run natively).
  - `d8.jar` (`D8` = 5,506/6,591 classes, 156 MB generated C++, 177 MB ELF) already compiles & links cleanly in **36.8 s** cold (`-O0 -j --gc=none`), and enters `D8.main -> D8Command.parse`, with Phase B runtime stdlib (`java.nio.file.*`, streams, etc.) remaining before native DEX/R8 execution succeeds end-to-end.
- **Pragmatic Default Proceeding Now:** Auto-compile and run native `apksigner` by default; keep `d8`/`r8` auto-compile gated behind `MCJ_NATIVE_TOOLS=1` until Phase B stdlib lands and native `D8`/`R8` output is bit-verified against the SDK JVM.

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

- **Question:** Now that `d8.jar` (5,506 classes / 156 MB generated C++) compiles & links cold in **36.8 s** (`load=329 ms`, `ir-gen=753 ms`, `aot_common.h` PCH `13.3 s`, 253 TUs `19.3 s`, `gold` link `2.46 s`), should `mcj aot` stick with parallel multi-TU C++20 + PCH + `.o` caching, or eventually add a direct LLVM / Cranelift backend?
- **Pragmatic Default Proceeding Now:** Stay on parallel multi-TU C++20 with LOC-budgeted sharding, adaptive `aot_common.h` PCH, per-TU `.o` disk cache, and fast linkers (`mold`/`lld`/`gold`), which now scales comfortably through 5,500+ class JARs.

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

- **Optional warm Kotlin daemon vs. stateless one-shot K2 (`dfaa558`):** Commit `dfaa558` removed the persistent `mcjd` daemon in favor of the stateless one-shot `McjKotlinRunner` (which starts a fresh JVM on each edit, making 1-file incremental Kotlin compiles ~4.8–6.8 s vs. ~1.05 s `kt` / 2.62 s total with the old warm daemon). Should `mcj` stay strictly daemon-free, or offer an opt-in idle-expiring warm K2 daemon (or eventually AOT-compile `kotlinc`)?
- **`memories` emulator verification & `make distribute`:** Both `mcj` debug (`46.52 MB`) and `mcj` release (`27.48 MB`) APKs have been verified end-to-end on a live Android 16 (`x86_64`) emulator (0 hard/soft/app-lock `dex2oat` errors, clean Material 3 UI render, cold start `2302–2376 ms` debug / `1586 ms` release vs Gradle debug `2495 ms`). `memories` `make distribute` still invokes debug `make apk` (`versionCode=1` without `--release` or `--bump-version`) — confirm if you want `make distribute` switched to `--release --bump-version`, and test device-only features (camera barcode scanner + `.env` API keys) on a physical device.
- **Minor `mcj dex` parity gaps (0 hits in `memories`):** `mcj dex` does not yet emit `dalvik.annotation.{InnerClass,EnclosingClass,EnclosingMethod,Signature,MemberClasses}`, explicit `monitor-enter`/`exit` for non-native `ACC_SYNCHRONIZED` methods, or `boolean[]` `aget-boolean`/`aput-boolean`. (Note: ART lock-verification warnings on `monitor-enter`/`exit` are now fixed: 23 -> 0.)
- **`mcj-javac` (`src/java/`) tradeoffs:**
  - Defaults to classfile **v49.0** (auto-bumping to v52/v55 with `StackMapTable` for interface `default`/`static`/`private` methods) for speed & DEX simplicity; reflective `Class.isRecord()`/`isSealed()` on HotSpot would require bumping to v60/v61 (or an opt-in `--release`/`-target`).
  - Lambdas & string concatenation stay DEX-ready (synthetic `$$Lambda$N` + `StringBuilder`, no `invokedynamic`), trading off 3 `indy`-reflection spec tests.
  - External `@Retention` uses a curated lookup table because `ClassSummary` in `src/classpath/` does not yet index annotations into `.mcjidx`.
