# Migrating an Android Project from Gradle to `mcj`

> **AI-Authored & Experimental Disclaimer**
>
> `mcj` and this migration guide were substantially authored with AI assistance and are experimental. Verify debug/release APKs, test suites, and signatures side-by-side before removing Gradle or relying on `mcj` for critical or production builds.

This guide is for AI agents and developers migrating an Android Java/Kotlin/Jetpack Compose project off Gradle (`gradlew`, `build.gradle.kts`, `settings.gradle.kts`) onto a standalone **`mcj.toml` + `Makefile`** build powered by `mcj`. For full CLI flags, environment variables, cache layout, and troubleshooting, see [`USAGE.md`](USAGE.md).

Reference migration: [`frgorp/memories`](https://github.com/frgorp/memories) (46k LOC Kotlin + Jetpack Compose + `kotlinx.serialization` + Firebase + CameraX + MLKit + 245 Robolectric/Roborazzi tests — zero Gradle).

---

## 1. Compatibility Matrix — Check Before You Migrate

### What Works Today (v0.4)

| Capability | Command / Config | Notes |
|---|---|---|
| **Declarative project manifest** | `mcj.toml` | `[project]`, `[sources]`, `[release]`, `[packaging]`, `[build_config]`, `[repositories]`, `[dependencies]`, `[debug_dependencies]`, `[test_dependencies]` |
| **Native Maven & Gradle Module Resolver** | Automatic in `mcj build` / `mcj test` | Resolves BOMs (`boms = [...]`), Gradle `.module` JSON (`available-at` Android variants like `compose.ui:ui` → `ui-android`), Maven `.pom` XML, highest-version conflict resolution, offline lockfile (`<1 ms`), caches in `~/.cache/mcj/maven/` (reuses `~/.gradle/caches/` read-only if present) |
| **Java & Plain Kotlin** | Native C++20 | Zero-JVM `.java` (Java 8–17) & plain `.kt` compilation (~20 ms) |
| **Kotlin K2 + Compose + Serialization** | `compose = true`, `serialization = true` | One-shot incremental K2 compiler (`McjKotlinRunner`), auto-downloads K2 + plugin JARs from Maven Central if missing |
| **`.env` → `BuildConfig.java`** | `[build_config]` in `mcj.toml` | Resolves `shell env → .env` with ordered fallback key lists; never echoes secrets; only rewrites on change |
| **Monotonic `versionCode` / `versionName`** | `--bump-version`, `--version-code`, `--version-name`, `VERSION_CODE`/`VERSION_NAME` | Persists monotonic counter (`.memories-version-code` / `.mcj-version-code`) using `max(git rev-list --count HEAD, prev + 1)` |
| **Standalone Resources & Manifest Merge** | Automatic (`aapt2`) | Incremental `aapt2 compile`/`link`, AAR `AndroidManifest.xml` merging (`tools:node="remove"`, `${applicationId}`, relative AAR component expansion, shared-component `<meta-data>` merging for Firebase/AndroidX), native `mcj` `R.java` → `R.jar` |
| **Standalone Fresh Debug APK** | `mcj build . --apk app.apk` | **100% native C++ multi-DEX** (`mcj dex`, DEX v035/v037 + `invokedynamic` desugaring — **zero `d8`**, ~5.6 s cold for 156 JARs / 42k classes) + global `~/.cache/mcj/lib-dex/` cache (~105 ms hardlink hit across `--clean`, `--clean-global-cache` purges) + 16 KB page alignment (`zipalign -P 16 4`) + v2+v3 signing (`--v1-signing-enabled false` for `min_sdk >= 24`) + `[packaging].abi_filters` / `--abi` + DEFLATE-compressed DEX (`MCJ_UNCOMPRESSED_DEX=1` for `-0`) + **auto-compiled native AOT `apksigner`** (~0.9 s hot repack, zero JVM with `--no-java-fallback`; `memories` debug APK `39.46 MiB` unfiltered / `24.61 MiB` `arm64-v8a`) |
| **Release R8 Shrinking & Custom Signing** | `mcj build . --release --apk app-rel.apk` | Runs Google R8 (`com.android.tools.r8.R8` from SDK `d8.jar`; auto-compiles native `apksigner`/`d8`/`r8` at `-O3` with `.fail` JVM fallback unless `--no-java-fallback`, native `D8` bit-exact and `R8` Phase B2 wrapping up) with `proguard_files` + AAR `proguard.txt` + `aapt2 --proguard`, strips non-runtime metadata (`*.proto`, `META-INF/*.kotlin_module`, `META-INF/*.version`, `DebugProbesKt.bin`, `META-INF/com.android.tools/**`, empty dirs; overridable via `[packaging].release_excludes`), and signs with `MCJ_RELEASE_STORE_*` env/dotenv (`memories` release APK `25.92 MiB` unfiltered / `11.07 MiB` `arm64-v8a`) |
| **Unit, Robolectric & Roborazzi Tests** | `mcj test . [--filter <pat>] [-Dkey=val]` | Compiles `app/src/test` with `-Xfriend-paths`, stages Robolectric `test_config.properties` + local `android-all-instrumented`, runs JUnit 4 / Coroutines / MockWebServer / Compose UI / Roborazzi (245/245 passing on `memories`) |
| **Static Android Lint** | `mcj lint . [--strict] [--sdk-lint]` | Fast native checks (~50 ms) on `mcj.toml`, `AndroidManifest.xml`, `res/`, `BuildConfig.*`, hardcoded secrets, permissions; optional `--sdk-lint` delegation |
| **Live Build Progress & Quiet Mode** | Default / `-q`, `--quiet` | Flushed `==> ...` phase lines (including Maven download counts & global `lib-dex` cache hits); completely silent on `UP-TO-DATE` no-ops |
| **Direct Multi-DEX & AOT Native Binaries** | `mcj dex`, `mcj aot` / `--native` | Native C++ multi-DEX splitting + `invokedynamic` desugaring (`mcj dex <in> -o <out.dex\|dir>`); pure Clang/LLVM IR AOT compiler (`mcj aot`, Linux `x86_64` & Android `arm64` ELF/`.so`, Pass 3 verifier, on-demand OpenSSL 3.5.10) |

### What Is Missing / Not Yet Supported

Do **not** delete Gradle if your project depends on any of the following without a workaround (or file a new `FR-N` in `FEATURE_REQUESTS.md` first):

1. **KSP / `kapt` / Annotation Processors** (Room, Hilt/Dagger, Moshi codegen, Glide compiler, AutoValue):
   - *Status:* Not implemented.
   - *Workaround:* Use manual DI, `kotlinx.serialization` (compiler plugin — supported!), DataStore, or raw SQLite/SQLiteOpenHelper.
2. **Multi-Module Projects** (`:core`, `:data`, `:feature-*`, `implementation(project(":..."))`):
   - *Status:* `mcj.toml` currently builds a single Android app module (`app/`).
3. **Product Flavors & Custom Build Types** (`flavorDimensions`, `freeDebug`, `staging`):
   - *Status:* Only `debug` and `release` variants exist today.
4. **Android App Bundles (`.aab`)**:
   - *Status:* Emits `.apk` only (no Play Store `.aab` packaging yet).
5. **Custom Gradle Code-Generation Plugins**:
   - `com.google.gms.google-services` (`google-services.json` → `res/values/values.xml`): *Workaround:* initialize Firebase programmatically via `FirebaseOptions.Builder` + `[build_config]` + `<provider android:name="com.google.firebase.provider.FirebaseInitProvider" android:authorities="${applicationId}.firebaseinitprovider" tools:node="remove" />`.
   - `viewBinding` / `dataBinding`, `protobuf-gradle-plugin`, `sqldelight`, `apollo-graphql`, `navigation-safe-args`, `aidl`: not generated automatically by `mcj`.
6. **Project-Local NDK / CMake C++ Builds inside `mcj build`**:
   - Prebuilt `.so` files inside AAR dependencies (`jni/<abi>/*.so`) **are** packaged automatically, but compiling project-local C/C++ JNI code (`externalNativeBuild`) must be triggered separately in your `Makefile`.
7. **On-Device Instrumented Tests (`app/src/androidTest`)**:
   - `mcj test` runs JVM + Robolectric tests (`app/src/test`), not instrumentation test APKs.
8. **Unused Resource Shrinking (`shrink_resources`)**:
   - R8 shrinks Java/Kotlin bytecode (`minify = true`) and `[packaging].abi_filters` / `--abi` filters native `.so` ABIs (`arm64-v8a`, etc.), while unused XML/drawable resource stripping (`shrink_resources = true`) is tracked in `FEATURE_REQUESTS.md` (FR-14).
9. **Private / Authenticated Maven Repos & Local `libs/*.jar` Dependencies**:
   - `[repositories]` supports unauthenticated HTTPS Maven repos (Google Maven, Maven Central, JitPack, etc.). Local `files("libs/foo.jar")` declarations in `mcj.toml` are not yet supported.
10. **Runtime Prerequisite — JRE 17–21 & Android SDK (Auto-Detected):**
    - No `javac`/JDK and no Gradle are required, and both `JAVA_HOME` (preferring JDK 17–21) and `ANDROID_HOME` (`platforms/android-<compile_sdk>`, `build-tools/*` with `aapt2`, `zipalign`, `apksigner.jar`, `d8.jar`) are **auto-detected automatically** even with unset env vars. Debug APKs no longer invoke `d8` (native C++ `mcj dex` + native AOT `apksigner` run with zero JVM), while a JRE 17–21 is still needed for Kotlin K2/Compose plugins, `mcj test`, and R8 JVM fallback.

---

## 2. Step-by-Step Migration Checklist

### Step 1: Audit Your Gradle Files
Inspect `settings.gradle(.kts)`, root `build.gradle(.kts)`, `app/build.gradle(.kts)`, and `gradle/libs.versions.toml`:
- Confirm none of the blockers in **"What Is Missing"** apply (especially KSP/kapt, multi-module, ViewBinding, or `google-services` plugin without programmatic init).
- List all repositories, BOMs, `implementation`/`api` deps, `debugImplementation` deps, `testImplementation` deps, ProGuard files, `compileSdk`/`minSdk`/`targetSdk`, `kotlin_version`, and `BuildConfig` fields.

### Step 2: Create `mcj.toml` at the Project Root

```toml
[project]
name = "MyApp"
application_id = "com.example.myapp"
namespace = "com.example.myapp"
compile_sdk = 35
min_sdk = 26
target_sdk = 35
version_code = 1
version_name = "1.0.0"
kotlin_version = "2.0.21"
jvm_target = "17"
compose = true
serialization = true
build_config = true
non_transitive_r_class = true
vector_drawables_support_library = true

[sources]
main = ["app/src/main/java", "app/src/main/kotlin"]
res = ["app/src/main/res"]
manifest = "app/src/main/AndroidManifest.xml"
test = ["app/src/test/java", "app/src/test/kotlin"]

[release]
minify = true
shrink_resources = false
proguard_files = ["app/proguard-rules.pro"]
# Optional custom release signing via shell env or .env:
#   MCJ_RELEASE_STORE_FILE, MCJ_RELEASE_STORE_PASSWORD,
#   MCJ_RELEASE_KEY_ALIAS, MCJ_RELEASE_KEY_PASSWORD
# (Falls back cleanly to ~/.android/debug.keystore if unset.)

[packaging]
excludes = ["/META-INF/AL2.0", "/META-INF/LGPL2.1"]
# Optional native ABI filter (also overridable via CLI `--abi arm64-v8a[,armeabi-v7a]`):
# abi_filters = ["arm64-v8a"]
# Optional override for default release metadata excludes (defaults strip *.proto,
# META-INF/*.kotlin_module, META-INF/*.version, DebugProbesKt.bin, META-INF/com.android.tools/**):
# release_excludes = []

# Optional: each key generates `public static final String <FIELD> = "...";`
# Values are resolved in order from shell env -> .env (empty string if unset).
[build_config]
API_KEY = ["MYAPP_API_KEY", "FALLBACK_API_KEY"]

[repositories]
urls = [
  "https://dl.google.com/dl/android/maven2",
  "https://repo1.maven.org/maven2",
]

[dependencies]
boms = [
  "androidx.compose:compose-bom:2024.10.01",
]
artifacts = [
  "androidx.core:core-ktx:1.13.1",
  "androidx.activity:activity-compose:1.9.3",
  "androidx.compose.ui:ui",
  "androidx.compose.material3:material3",
]

[debug_dependencies]
artifacts = [
  "androidx.compose.ui:ui-tooling",
  "androidx.compose.ui:ui-test-manifest",
]

[test_dependencies]
artifacts = [
  "junit:junit:4.13.2",
  "org.robolectric:robolectric:4.14.1",
  "androidx.compose.ui:ui-test-junit4",
  "androidx.test.ext:junit:1.2.1",
]
```

> **Tip on Compose / Kotlin versions:** Make sure `kotlin_version` matches a published Kotlin 2.x version (e.g. `2.0.21`) and that your BOM/library versions are compatible with that Kotlin version.

### Step 3: Verify Everything Side-by-Side (Before Deleting Gradle!)

Run every verification command using `mcj` against your project while Gradle files are still intact as a reference:

```bash
# 1. Static checks
mcj lint .

# 2. Dependency resolution + resource linking + BuildConfig check
mcj build . --check

# 3. Clean standalone Debug APK + signature check (reuses global ~/.cache/mcj/lib-dex/ on repeat --clean!)
mcj build . --clean --no-java-fallback --apk ./app-debug.apk
"$ANDROID_HOME/build-tools/$(ls "$ANDROID_HOME/build-tools" | sort -V | tail -1)/apksigner" verify --verbose ./app-debug.apk

# 4. Clean standalone Release APK (R8 shrunk) + signature check
mcj build . --release --apk ./app-release.apk
"$ANDROID_HOME/build-tools/$(ls "$ANDROID_HOME/build-tools" | sort -V | tail -1)/apksigner" verify --verbose ./app-release.apk

# 5. Full unit + Robolectric + Compose UI test suite
mcj test .
```

If you have a device/emulator connected, install and smoke-test both APKs (`adb install -r ./app-debug.apk` and `./app-release.apk`).

### Step 4: Add a `Makefile` That Auto-Bootstraps `mcj`

```makefile
MCJ_REPO ?= https://github.com/frgorp/mcj.git
MCJ_DIR  ?= $(CURDIR)/.mcj

ifndef MCJ
  ifneq ($(wildcard $(CURDIR)/../mcj/build/mcj),)
    MCJ_BIN := $(CURDIR)/../mcj/build/mcj
  else ifneq ($(wildcard $(HOME)/.local/bin/mcj),)
    MCJ_BIN := $(HOME)/.local/bin/mcj
  else
    MCJ_BIN := $(MCJ_DIR)/build/mcj
  endif
else
  MCJ_BIN := $(MCJ)
endif

.PHONY: mcj compile dex apk apk-release test lint check clean

mcj:
	@if [ ! -x "$(MCJ_BIN)" ]; then \
		if [ ! -d "$(MCJ_DIR)/.git" ]; then git clone --depth 1 "$(MCJ_REPO)" "$(MCJ_DIR)"; fi; \
		$(MAKE) -C "$(MCJ_DIR)" build; \
	fi

compile: mcj
	@"$(MCJ_BIN)" build "$(CURDIR)" --no-dex

dex: mcj
	@"$(MCJ_BIN)" build "$(CURDIR)"

apk: mcj
	@"$(MCJ_BIN)" build "$(CURDIR)" --apk "$(CURDIR)/app-debug.apk"

apk-release: mcj
	@"$(MCJ_BIN)" build "$(CURDIR)" --release --apk "$(CURDIR)/app-release.apk"

test: mcj
	@"$(MCJ_BIN)" test "$(CURDIR)"

lint: mcj
	@"$(MCJ_BIN)" lint "$(CURDIR)"

check: lint test dex

clean:
	@rm -rf "$(CURDIR)/app-debug.apk" "$(CURDIR)/app-release.apk" "$(CURDIR)/app/build/mcj"

apk-clean: mcj
	@"$(MCJ_BIN)" build "$(CURDIR)" --clean --apk "$(CURDIR)/app-debug.apk"
```

> **Note on `clean` vs. `--clean-global-cache`:** `make apk-clean` (`mcj build --clean`) clears per-project `app/build/mcj/` while reusing global `~/.cache/mcj/lib-dex/` (hardlinking pre-dexed Maven library shards in ~105 ms instead of re-dexing!). Pass `--clean-global-cache` only when you explicitly want to wipe `~/.cache/mcj/`.

### Step 5: Remove Gradle & Clean Up

Once Step 3 passes cleanly:
1. Delete Gradle files:
   ```bash
   rm -rf gradlew gradlew.bat gradle/ settings.gradle settings.gradle.kts \
          build.gradle build.gradle.kts app/build.gradle app/build.gradle.kts \
          gradle.properties app/build/
   ```
2. Add `.mcj/` and `app/build/` to `.gitignore`.
3. Re-run from a **100% Gradle-free working tree** to prove zero hidden Gradle artifact dependencies:
   ```bash
   make clean
   make lint
   make apk
   make test
   ```
4. Update your project's `README.md` / `AGENTS.md` to document `mcj.toml` and `make apk` / `make test` / `make lint`.

---

## 3. Troubleshooting & Filing Feature Requests

- **Missing transitive class at runtime / test time:** Delete `app/build/mcj/<variant>/deps.lock` (or `test-deps.lock`) and re-run with `--clean`. If an artifact uses an unusual Maven classifier or Gradle variant attribute, inspect its `.module`/`.pom` in `~/.cache/mcj/maven/`.
- **Robolectric offline / SDK JARs:** `mcj test` automatically symlinks cached `android-all-instrumented-*.jar` files from `~/.m2/repository/`, `~/.cache/mcj/maven/`, and `~/.gradle/caches/` into Robolectric's local dependency dir. On a brand-new machine without `~/.m2`, ensure internet access on the first Robolectric run so Robolectric can fetch `android-all-instrumented`.
- **Need a missing Gradle feature (e.g. KSP, multi-module, `.aab`, local `libs/*.jar`)?** Add a new `FR-N` section to [`FEATURE_REQUESTS.md`](FEATURE_REQUESTS.md) describing the exact `mcj.toml` schema and target project behavior.
