# Feature Requests for `mcj` (Standalone Gradle-Free Android Builds)

> **Status: ALL IMPLEMENTED & VERIFIED (v0.4)** — FR-1 through FR-7 are implemented and verified end-to-end against `../memories` with zero Gradle artifacts:
> - **FR-1 (Maven / Gradle Module Resolver):** Resolves `mcj.toml` BOMs, `.module` JSON, `.pom` XML, `available-at` Android variants, highest-version conflict resolution, reachability pruning, offline lockfile (`<1 ms`), and automatic Kotlin K2 toolchain downloads (`src/android/maven_resolver.{h,cpp}`).
> - **FR-2 (Standalone `aapt2` / Manifest Merger / Fresh APK):** Incremental `aapt2 compile`/`link`, AAR `AndroidManifest.xml` merging (`tools:node="remove"`, `${applicationId}`, relative component expansion, shared-component `<meta-data>` merging), native `mcj` `R.java` -> `R.jar`, cached library multi-DEX, fresh APK assembly (`1.29 s` hot rebuild, `apksigner verify` v2+v3 OK) (`src/android/android_packager.{h,cpp}`).
> - **FR-3 (`.env` -> `BuildConfig.java` & Version Stamping):** Resolves `[build_config]` from shell env -> `.env` without echoing secrets, supports `--bump-version` / `--version-code` / `--version-name` / `VERSION_CODE` / `VERSION_NAME` (`src/android/mcj_toml.{h,cpp}`).
> - **FR-4 (`--release` R8 Shrinking & Custom Keystore Signing):** Runs R8 (`com.android.tools.r8.R8` from SDK `d8.jar`) with `proguard_files` + AAR `proguard.txt` + `aapt2 --proguard` and custom release keystore env/`.env` with clean fallback to `debug.keystore` (`src/android/android_packager.cpp`).
> - **FR-5 (`mcj test` with Robolectric & Roborazzi):** Compiles `app/src/test` with `-Xfriend-paths`, generates Robolectric `test_config.properties` + local `android-all-instrumented` resolver, and runs JUnit 4 / Compose UI / Roborazzi via `McjJUnitRunner` (**245/245 tests in `memories` passed in 17.6 s**!) (`src/android/test_runner.{h,cpp}`, `runner/McjJUnitRunner.java`).
> - **FR-6 (`mcj lint`):** Fast native Android static checks on `mcj.toml`, `AndroidManifest.xml`, `res/`, and Kotlin/Java sources (`43 ms` on `memories`, 0 errors/warnings) + optional `--sdk-lint` (`src/android/lint_runner.{h,cpp}`).
> - **FR-7 (Live Build Progress Output):** Real-time flushed phase status lines during Maven resolution/downloads, `aapt2`, Java/Kotlin compilation, DEX emission, R8 shrinking, and APK packaging/signing — silent on `UP-TO-DATE` no-ops and supports `-q` / `--quiet`.

---

`../memories` has removed Gradle (`gradlew`, `build.gradle.kts`, `settings.gradle.kts`, `app/build.gradle.kts`, `gradle/`) and replaced it with a declarative [`mcj.toml`](../memories/mcj.toml) + `Makefile`.

Right now, `mcj build ../memories --apk memories.apk` reads `mcj.toml` for project metadata (`compile_sdk`, `kotlin_version`, `jvm_target`, `namespace`, `compose`, `serialization`), compiles `.java` + `.kt` (one-shot incremental K2), emits `classes.dex` natively in C++, and repacks/signs the APK — **provided** cached Gradle build artifacts (`dependencies.pb`, `R.jar`, `BuildConfig.java`, base APK, and `~/.gradle/caches`) already exist on disk.

To make `mcj` **100% standalone from a fresh `git clone`** with zero Gradle anywhere, please implement the following features:

---

## FR-1 (P0): Native Maven / Google Dependency Resolver (`mcj.toml` → Classpath & AARs)

**Current gap:** `project_builder.cpp` reads AGP's `app/build/intermediates/.../dependencies.pb` and searches `~/.gradle/caches/modules-2/files-2.1/`. Fresh clones (or dependency additions/upgrades in `mcj.toml`) cannot resolve or download dependencies without Gradle.

**Requested behavior:**
- Parse `[repositories]`, `[dependencies]` (including `bom = [...]`), `[debug_dependencies]`, and `[test_dependencies]` from `mcj.toml` (see `../memories/mcj.toml` for the exact format).
- Resolve transitive Maven POMs / Gradle Module Metadata (`.module` / `.pom`) and BOM `<dependencyManagement>` versions from Google Maven (`https://dl.google.com/dl/android/maven2`) and Maven Central (`https://repo1.maven.org/maven2`).
- Download and cache JARs/AARs under `~/.cache/mcj/maven/` (and optionally check `~/.gradle/caches/modules-2/files-2.1/` as a read-only fallback if already cached locally).
- Also fetch the Kotlin compiler + plugin JARs (`kotlin-compiler-embeddable`, `kotlin-build-tools-api`, `kotlin-build-tools-impl`, `kotlin-compose-compiler-plugin-embeddable`, `kotlin-serialization-compiler-plugin-embeddable`, `kotlin-stdlib`, etc.) from Maven Central if not already present locally.
- Generate a lockfile or cached resolved dependency graph so subsequent incremental builds resolve the classpath in `< 1 ms` offline.

---

## FR-2 (P0): Standalone Android Resource Compilation, Manifest Merging & Fresh APK Packaging (`aapt2`)

**Current gap:** `mcj build --apk` requires a pre-existing `app/build/outputs/apk/{debug,release}/app-*.apk` (from a prior Gradle build) and `app/build/intermediates/.../R.jar`. Editing `app/src/main/res/*` or `AndroidManifest.xml`, or building on a fresh clone, does not regenerate `R.jar` or repack resources/manifest/native `.so` libraries.

**Requested behavior:**
- Detect `aapt2` from `$ANDROID_HOME/build-tools/*`.
- Run `aapt2 compile` incrementally on `app/src/main/res/` and extracted AAR `res/` directories (caching `.flat` files under `app/build/mcj/`).
- Merge `app/src/main/AndroidManifest.xml` with AAR `AndroidManifest.xml` files (honoring `tools:node="remove"`, e.g. `FirebaseInitProvider` removal in `memories`, and placeholder substitution like `${applicationId}`).
- Run `aapt2 link` to emit:
  - `R.java` / `R.jar` (compiled natively via `mcj` into `R.jar` for the Kotlin/Java classpath, supporting `non_transitive_r_class = true`).
  - Base resource APK (`resources.arsc`, compiled XMLs, `AndroidManifest.xml`).
- Pre-dex dependency JARs/AARs once (cached per-artifact `.dex` using `mcj dex` or `d8` fallback if `invokedynamic` is encountered in third-party JARs, with multi-DEX splitting when method/type refs exceed 65,536).
- Package merged resources + library DEXes + app `classes.dex` + AAR `assets/` & `jni/<abi>/*.so` + `META-INF/services/` into a fresh APK, then `zipalign` + `apksigner` — completely eliminating the need for any pre-existing Gradle base APK.

---

## FR-3 (P0): Native `.env` → `BuildConfig.java` Generation & Monotonic `versionCode` / `versionName`

**Current gap:** `mcj` compiles whatever `app/build/generated/source/buildConfig/<variant>/.../BuildConfig.java` was left over from Gradle. Editing `.env` keys (e.g. `MEMORIES_GEMINI_API_KEY`, `MEMORIES_FIREBASE_*`, `MEMORIES_GOOGLE_WEB_CLIENT_ID`) or bumping `versionCode` / `versionName` for Firebase App Distribution does not take effect.

**Requested behavior:**
- Parse `[build_config]` entries in `mcj.toml` and resolve values from shell env → `.env` (supporting primary + fallback key lists, matching `memories`'s `MEMORIES_*` → `EXPO_PUBLIC_*` order, never echoing raw secret values).
- Generate `app/build/mcj/<variant>/generated/BuildConfig.java` (with `DEBUG`, `APPLICATION_ID`, `BUILD_TYPE`, `VERSION_CODE`, `VERSION_NAME`, and all custom `String` fields) only rewriting when content changes (so incremental builds stay `UP-TO-DATE` when `.env` is unchanged).
- Support monotonic `versionCode` / `versionName` stamping into `AndroidManifest.xml` (e.g. `--bump-version` using `max(git rev-list --count HEAD, prev + 1)` persisted in `.memories-version-code`, or explicit `--version-code` / `--version-name` / `VERSION_CODE` / `VERSION_NAME` env overrides).

---

## FR-4 (P1): Release Mode (`--release`), R8 Shrinking & Custom Keystore Signing

**Current gap:** `mcj build --apk` always repacks the debug APK (~42 MB) and signs with `~/.android/debug.keystore`.

**Requested behavior:**
- Support `--release` with optional ProGuard/R8 shrinking using `proguard_files` from `mcj.toml` (e.g. `app/proguard-rules.pro`) so release APKs shrink down to ~3 MB.
- Support custom signing credentials via env / `.env` (`MEMORIES_RELEASE_STORE_FILE`, `MEMORIES_RELEASE_STORE_PASSWORD`, `MEMORIES_RELEASE_KEY_ALIAS`, `MEMORIES_RELEASE_KEY_PASSWORD`), falling back cleanly to `~/.android/debug.keystore` when unset (for sideloading & local Google Sign-In SHA-1 parity).

---

## FR-5 (P1): Unit Test Runner (`mcj test`) with Robolectric & Roborazzi Support

**Current gap:** `mcj` only compiles `app/src/main`; there is no way to run `app/src/test` unit tests or regenerate `docs/screenshots/*.png` without Gradle.

**Requested behavior:**
- Add `mcj test <project-dir> [--filter <pattern>] [-Dkey=value ...]`.
- Compile `app/src/test/java` + `app/src/test/kotlin` against main classes + `[test_dependencies]` from `mcj.toml` (JUnit 4, `kotlinx-coroutines-test`, `mockwebserver`, `robolectric`, `roborazzi`, `compose-ui-test-junit4`).
- Execute JUnit 4 tests on JVM (passing through `-Dmemories.recordScreenshots=true` and Robolectric Android resource/manifest properties so headless Roborazzi screenshot tests work out of the box).

---

## FR-6 (P2): Static Checks / Android Lint (`mcj lint`)

**Current gap:** No static Android lint check once Gradle is removed.

**Requested behavior:**
- Optional `mcj lint <project-dir>` invoking Android SDK's standalone `lint` CLI (or basic manifest/resource/API-level checks) against `mcj.toml` + `app/src/main`.

---

## FR-7 (P1): Live Phase-by-Phase Build Progress Output (`mcj build`)

**Current gap:** `mcj build` runs all build phases silently and only prints the single `[mcj build] ...` summary line at the very end. During multi-second operations (Maven downloads, `aapt2`, Kotlin K2 incremental or clean compiles taking 4–35s, DEX emission, APK packaging/signing), the terminal sits completely blank with no indication of progress.

**Requested behavior:**
- Flush concise, real-time phase status lines to stdout/stderr as each phase begins and finishes (e.g. `==> [1/5] Resolving dependencies (154 JARs)...`, `==> [2/5] Compiling Kotlin (3 dirty files)...`, `==> [3/5] Emitting classes.dex (1,703 classes)...`, `==> [4/5] Packaging & signing memories.apk...`), while skipping/suppressing noisy output on instant `UP-TO-DATE` no-ops (or honoring a `--quiet` / `-q` flag for scripted usage).
- For long downloads (FR-1 Maven/AAR fetches) or `aapt2` / Kotlin K2 steps, print progress counts (e.g. `Downloading artifact 12/48...`) so users know the build is actively making progress.
