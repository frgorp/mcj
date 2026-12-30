# Open Design & Product Questions for `mcj aot`

This document tracks architectural, specification, and product questions raised while upgrading `mcj aot` into a spec-compliant ahead-of-time compiler for arbitrary JARs. For each question, we document the **pragmatic default** we are proceeding with now so implementation is not blocked; please review and override any default you want changed.

---

## 1. Memory Management & Garbage Collection Strategy

- **Question:** What GC / memory reclamation policy should `mcj aot` binaries use by default across Linux `host` and `android-arm64` targets?
- **Context:**
  - Boehm GC (`libgc`) headers are not installed on standard dev machines and are not shipped in the Android NDK.
  - Pure bump/leak allocation works for short-lived CLIs but OOMs on allocation-heavy benchmarks and ART/OpenJDK conformance tests (e.g., ART `074-gc-thrash`, collection stress tests).
- **Options:**
  1. Built-in stop-the-world mark-sweep GC in `libmcj_rt.a` (using generated `McjObj::mcj_trace()` + registered static roots + conservative stack scan, triggered by heap threshold or `System.gc()`).
  2. Optional Boehm GC (`libgc`) linked dynamically/statically when installed.
  3. Arena / no-GC mode (`--no-gc`) for tiny short-lived CLI tools.
- **Pragmatic Default Proceeding Now:** Option 1 behind a clean `mcj_alloc<T>()` / `mcj_alloc_bytes()` abstraction in `libmcj_rt.a` (default 128 MB threshold configurable via `MCJ_GC_THRESHOLD_MB`, disabled under ASan), with `#ifdef MCJ_USE_BOEHM_GC` hookability so the allocator/collector can be swapped without touching bytecode lowering.

---

## 2. JDK Standard Library Coverage & Licensing

- **Question:** How far should `mcj aot` go in implementing the Java SE / Android libcore standard library, and should it ever AOT-compile bytecode directly from `java.base.jmod`?
- **Context:**
  - Arbitrary JARs depend heavily on `java.lang.*`, `java.util.*` (collections, regex, streams), `java.io.*`, `java.nio.*`, `java.math.*`, `java.util.concurrent.*`, `java.util.zip.*`, `java.net.*`, `java.time.*`, and `java.security.*`.
  - Compiling bytecode directly from OpenJDK's `java.base.jmod` is powerful (large pure-Java surface area) but introduces OpenJDK `jdk.internal.*` / `Unsafe` / native VM intrinsics dependencies AND GPLv2+Classpath-Exception licensing considerations for statically linked native binaries. Android libcore (AOSP) is Apache 2.0, while a clean-room C++20 runtime has zero third-party license entanglement and fast compile times.
- **Options:**
  1. Clean-room C++20 runtime (`src/native/runtime/`, compiled once to cached `libmcj_rt.a`) covering core Java SE / Android libcore APIs.
  2. Hybrid: C++20 runtime for VM-coupled/native core classes + optional AOT compilation of pure-Java stdlib classes from user-supplied `--boot-jar` (e.g., Apache-2.0 libcore or OpenJDK `java.base.jmod` when explicitly opted in).
- **Pragmatic Default Proceeding Now:** Option 1 (clean-room C++20 `libmcj_rt.a` with zero external deps beyond `-lpthread -lz`) with a clean hook in `aot_loader` to explore optional `--boot-jar` fallback later if desired.

---

## 3. Closed-World Optimization vs. Full Reflection & Dynamic Classloading

- **Question:** Should `mcj aot` assume a closed world (tree-shaking unreachable classes/methods like GraalVM Native Image) by default, or preserve all classes and full reflection metadata?
- **Context:**
  - Real-world JARs often pull in large dependency graphs where only 5–15% of classes are reachable from `main`, making reachability tree-shaking critical for fast native compilation and small binary size.
  - However, `Class.forName(...)`, `ServiceLoader` (`META-INF/services/*`), serialization libraries (e.g., Gson/Jackson), and reflection-heavy conformance tests access classes/fields/methods dynamically.
  - Dynamic bytecode loading (`ClassLoader.defineClass`, runtime `java.lang.reflect.Proxy` bytecode generation) would require bundling a bytecode interpreter or JIT in the binary.
- **Options:**
  1. Closed-world with reachability tree-shaking by default, auto-keeping `META-INF/services/*` providers, plus `--keep <class-or-prefix>` and `--all-classes` flags, and static `McjClassInfo` field/method metadata tables for reflection.
  2. Always compile all classes (`--all-classes` default) with full reflection metadata.
  3. Bundle an embedded interpreter for `defineClass` / dynamic proxies.
- **Pragmatic Default Proceeding Now:** Option 1 (reachability analysis from `main` + `META-INF/services/*` + `--keep` roots, `--all-classes` opt-out, static `McjClassInfo` reflection tables, and `UnsupportedOperationException` for runtime `defineClass`).

---

## 4. Native Backend: Multi-TU C++20 vs. Direct LLVM / Cranelift

- **Question:** Should `mcj aot` continue targeting multi-TU C++20 compiled in parallel via `g++`/`clang++`, or introduce a direct LLVM / Cranelift / custom machine-code backend?
- **Context:**
  - Multi-TU C++20 + precompiled `libmcj_rt.a` keeps `mcj` zero-dependency (no 500 MB LLVM linkage), leverages `g++`/`clang++ -O3` vectorization & inlining, and supports Android NDK cross-compilation out of the box.
  - For very large JARs (thousands of classes), C++ parsing/optimization time in `g++` is slower than direct LLVM/Cranelift emission, and exact stack-map GC roots / `StackOverflowError` recovery are harder in portable C++.
- **Pragmatic Default Proceeding Now:** Multi-TU C++20 splitting (partitioning classes across parallel `g++ -c` / `clang++ -c` jobs + cached `libmcj_rt.a`), keeping the lowered IR clean enough that a future LLVM backend could plug in later if compile latency becomes a bottleneck.

---

## 5. JNI (`ACC_NATIVE`), Third-Party `.so` Libraries & Android Framework APIs

- **Question:** How should `mcj aot` handle arbitrary JARs containing `native` methods (JNI) or referencing Android framework APIs (`android.*`)?
- **Context:**
  - Pure Java/Kotlin JARs only use JDK internal `native` methods (handled by `libmcj_rt.a`), whereas some libraries (SQLite, Netty, LWJGL, Android apps) declare custom `native` methods backed by `.so` shared libraries via JNI (`JNIEnv*`).
  - Android apps compiled with `--target android-arm64` may call Android SDK APIs (`android.util.Log`, `android.os.*`, etc.).
- **Options:**
  1. Emit `UnsatisfiedLinkError` for unknown `native` methods (binding only JDK runtime natives).
  2. Implement a C-ABI `JNIEnv` compatibility shim + `System.loadLibrary` (`dlopen`/`dlsym`) so standard JNI `.so` libraries work natively.
  3. Add Android NDK bindings (`__android_log_print`, etc.) for common `android.*` APIs on `android-arm64`.
- **Pragmatic Default Proceeding Now:** Option 1 initially so pure-Java/Kotlin JARs work reliably and fail loudly on missing JNI; revisit Option 2/3 once core JVMS + OpenJDK/ART conformance suites are green.

---

## 6. CLI & Packaging Conventions for Arbitrary JARs

- **Question:** What should the default CLI behavior and output semantics be for `mcj aot`?
- **Details to confirm:**
  - Should `mcj aot app.jar` automatically follow `Class-Path:` entries in `META-INF/MANIFEST.MF` relative to `app.jar`?
  - Should all non-`.class` files in input JARs be embedded into the native binary by default (with a size cap or `--no-resources` flag) so `Class.getResourceAsStream()` works out of the box?
  - Should uncaught exceptions in `main` print OpenJDK-format stack traces to `stderr` and exit with code `1`?
- **Pragmatic Default Proceeding Now:** Auto-detect `Main-Class` and relative `Class-Path` from `META-INF/MANIFEST.MF`, support Multi-Release JARs (`META-INF/versions/<N>/`), embed non-`.class` resources by default, and format uncaught exceptions on `stderr` with exit code `1` matching OpenJDK `java`.

---

## 7. Bytecode Verification vs. Runtime Safety Checks

- **Question:** Should `mcj aot` run a full JVMS Pass 3 type-checking verifier (`StackMapTable` / dataflow type verification) at AOT compile time, or accept well-formed bytecode from `javac`/`kotlinc` while enforcing all JVMS runtime checks?
- **Context:**
  - Full `StackMapTable` verification catches deliberately malformed classfiles (some OpenJDK hotspot verifier negative tests expect `VerifyError`), whereas real-world JARs produced by `javac`/`kotlinc`/Kotlin/Scala/Proguard/ASM occasionally have quirks in older Java <= 6 bytecode (no `StackMapTable`, `jsr`/`ret` subroutines).
- **Pragmatic Default Proceeding Now:** Enforce structural classfile & bytecode safety checks at AOT time plus 100% of JVMS runtime checks (`NullPointerException`, `ClassCastException`, `ArrayIndexOutOfBoundsException`, `NegativeArraySizeException`, `ArrayStoreException`, `ArithmeticException`, `IllegalMonitorStateException`, `ExceptionInInitializerError`, `AbstractMethodError`, `NoSuchMethodError`, `NoClassDefFoundError`), supporting both Java <= 6 (`jsr`/`ret`) and Java 7–25 bytecode.

---

## 8. Host Toolchain & Conformance Suite Notes (Environment Observations)

- On the current development machine:
  - `g++` 15.2.0, `cmake`, `zlib`, `pthreads`, OpenJDK 27.0.1 (`jmods/` present), JDK 17 (`~/.cache/mulingo-toolchain/jdk-17`), and Android SDK 35 (`~/.cache/classicmaclauncher-sdk`) are available.
  - `Android NDK` is not installed locally, so `--target android-arm64` cross-compilation tests cannot run on this host until NDK is installed (host Linux `x86_64` tests run fully).
  - `detect_java_home()` currently finds JRE-only `/usr/lib/jvm/java-25-openjdk-amd64` (missing `jmods/`) when `JAVA_HOME` is unset; worth deciding whether `detect_java_home()` should prefer a JDK containing `jmods/java.base.jmod`.

---

## 9. Android ART vs. OpenJDK Specification Divergences

- **Question:** Where Android ART/libcore and modern OpenJDK (17–25+) deliberately differ in observable behavior, which specification should `mcj aot` follow by default (and should `--target android-arm64` switch defaults)?
- **Concrete Divergences Observed in Conformance Suites:**
  1. **Built-in exception detail message format** (`201-built-in-except-detail-messages`, `427-bounds`, `003-omnibus-opcodes`): OpenJDK emits `"Index 2 out of bounds for length 1"` and `"class Foo cannot be cast to class Bar"`, whereas ART emits `"length=1; index=2"` and `"Foo cannot be cast to Bar"`.
  2. **`String.getChars` destination overflow** (`020-string`): OpenJDK 17+ throws `StringIndexOutOfBoundsException`, whereas older ART throws `ArrayIndexOutOfBoundsException`.
  3. **`ByteBuffer.allocateDirect().hasArray()`** (`070-nio-buffer`): `false` on OpenJDK vs. `true` on Android ART.
- **Pragmatic Default Proceeding Now:** Match modern OpenJDK (17–25) behavior by default on both targets so differential tests against host `java` match byte-for-byte; revisit adding an optional `--compat android` flag if Android-specific exception message parity is needed.

---

## 10. Android APK / `memories` Follow-Ups

- **On-device smoke test:** No `adb` device/emulator is attached on this host (and no `.env` is present in `../memories`), so after rebuilding `mcj` please verify `make apk` launch and barcode scanner on-device.
- **`memories` `make distribute` target:** In `memories` `54c64a1`, `make distribute` invokes `make apk` (debug, 100 MB, `versionCode=1` without `--release` or `--bump-version`), and `.gradle/` was removed from `.gitignore`. Confirm if you want `make distribute` switched to `--release --bump-version`.
- **Minor `mcj dex` parity gaps (0 hits in `memories`):** `mcj dex` does not yet emit `dalvik.annotation.{InnerClass,EnclosingClass,EnclosingMethod,Signature,MemberClasses}`, explicit `monitor-enter`/`exit` for non-native `ACC_SYNCHRONIZED` methods, or `boolean[]` `aget-boolean`/`aput-boolean`. Confirm priority for non-`memories` apps.

---

## 11. Java Frontend: Native C++ `src/java/` vs. AOT-Compiled `javac`/`ecj`

- **Question:** Once `mcj aot` matures, should `mcj`'s Java compiler remain the native C++20 frontend (`src/java/`) or switch to AOT-compiling OpenJDK `javac` / Eclipse `ecj`?
- **Context:**
  - `src/java/` compiles simple Android/Java sources in milliseconds (~20 ms warm) with zero external dependency or license entanglement (and shares AST lowering with `src/kotlin/kt_frontend.cpp`).
  - AOT-compiled `javac`/`ecj` would offer instant 100% JLS coverage (including full annotation processing and complex type inference), at the cost of a much larger stdlib/reflection surface in `libmcj_rt.a`, slower startup/binary size, and GPLv2+CPE / EPL-2.0 licensing.
- **Pragmatic Default Proceeding Now:** Keep, expand, and optimize the native C++20 `src/java/` frontend (Java 8–21 constructs + bytecode/speed optimizations) while preserving the `javac.real` fallback shim for unsupported edge cases.

---

## 12. Native Java Frontend (`src/java/`) Tradeoffs

- **Default classfile version (v49.0 vs. v60/v61):** Currently defaults to **v49.0** (auto-bumping to v52 for interface `default`/`static`/`InterfaceMethodref` and v55 for interface `private`, emitting `StackMapTable` for `>=v50`) for compile speed and DEX simplicity. `Record` and `PermittedSubclasses` attributes are emitted so `r instanceof Record`, accessors, and `equals`/`hashCode`/`toString` work, but reflective `Class.isRecord()` / `Class.isSealed()` on HotSpot require bumping to v60/v61 (or an opt-in `--release`/`-target`).
- **DEX-ready lambdas & string concatenation vs. `invokedynamic`:** Lambdas and string concatenation continue lowering to synthetic `$$Lambda$N` classes and `StringBuilder` so outputs feed straight into `mcj dex` without desugaring. This trades off `invokedynamic`-specific reflection tests (3 of 261 in the spec suite). Confirm if a JVM-only flag to emit `invokedynamic` is desired later.
- **External `@Retention` lookup table:** Same-CU `@interface` declarations read `@Retention` directly, while external classpath annotations use a curated lookup table because `ClassSummary` in `src/classpath/` does not yet index annotations. Confirm if indexing annotation metadata into `.mcjidx` is worth the added cache/parse cost.

