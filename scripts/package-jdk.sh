#!/usr/bin/env bash
set -euo pipefail

# Package mcj into a drop-in JDK toolchain directory (mcj-jdk) that can replace JAVA_HOME.
#
# Layout:
#   <out>/
#     bin/javac        -> mcj drop-in compiler wrapper (falls back to javac.real unless MCJ_STRICT=1)
#     bin/javac.real   -> symlink to base JDK's javac
#     bin/mcj          -> native C++20 mcj binary
#     bin/mcj-d8       -> d8-compatible wrapper backed by native `mcj dex`
#     bin/java, jar, javap, jlink, keytool, ... -> symlinks to base JDK
#     lib, conf, include, jmods, legal, release -> symlinks to base JDK
#     runner/McjKotlinRunner.java
#     runner/mcj-kotlin-runner.jar
#     gradle/mcj-init.gradle
#     env.sh

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="$ROOT_DIR/dist/mcj-jdk"
BASE_JDK=""
TAR_OUT=""
SKIP_BUILD=false

usage() {
  cat <<'EOF'
Usage: scripts/package-jdk.sh [options]

Options:
  -o, --out <dir>        Output directory for mcj-jdk (default: dist/mcj-jdk)
  --base-jdk <dir>       Underlying JDK to wrap (auto-detected: prefers JDK 17-21 with javac & jlink)
  --tar <path.tar.gz>    Also create a distributable tarball
  --skip-build           Use existing build/mcj without rebuilding
  -h, --help             Show this help
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    -o|--out) OUT_DIR="$2"; shift 2 ;;
    --base-jdk) BASE_JDK="$2"; shift 2 ;;
    --tar) TAR_OUT="$2"; shift 2 ;;
    --skip-build) SKIP_BUILD=true; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

is_complete_jdk() {
  local d="$1"
  [[ -d "$d" && -x "$d/bin/java" && -x "$d/bin/javac" && -x "$d/bin/jlink" ]]
}

detect_base_jdk() {
  local candidates=()
  if [[ -n "${JAVA_HOME:-}" && "$JAVA_HOME" != "$OUT_DIR" ]]; then
    candidates+=("$JAVA_HOME")
  fi
  candidates+=(
    "$HOME/.cache/mulingo-toolchain/jdk-17"
    "/usr/lib/jvm/java-17-openjdk-amd64"
    "/usr/lib/jvm/java-21-openjdk-amd64"
    "/usr/lib/jvm/default-java"
    "/usr/lib/jvm/java-25-openjdk-amd64"
  )
  # Also scan /usr/lib/jvm/*
  if [[ -d /usr/lib/jvm ]]; then
    for d in /usr/lib/jvm/*; do
      [[ -d "$d" ]] && candidates+=("$d")
    done
  fi

  local c real_c
  for c in "${candidates[@]}"; do
    [[ -d "$c" ]] || continue
    real_c="$(readlink -f "$c" 2>/dev/null || echo "$c")"
    # Avoid self-wrapping an existing mcj-jdk
    [[ -f "$real_c/bin/mcj" ]] && continue
    if is_complete_jdk "$real_c"; then
      echo "$real_c"
      return 0
    fi
  done
  return 1
}

if [[ -z "$BASE_JDK" ]]; then
  BASE_JDK="$(detect_base_jdk || true)"
fi
if [[ -z "$BASE_JDK" ]] || ! is_complete_jdk "$BASE_JDK"; then
  echo "Error: Could not locate a complete base JDK (with java, javac, jlink). Pass --base-jdk <dir>." >&2
  exit 1
fi
BASE_JDK="$(readlink -f "$BASE_JDK")"

if [[ "$SKIP_BUILD" != true || ! -x "$ROOT_DIR/build/mcj" ]]; then
  cmake -S "$ROOT_DIR" -B "$ROOT_DIR/build" -DCMAKE_BUILD_TYPE=Release >/dev/null
  cmake --build "$ROOT_DIR/build" -j"$(nproc)" >/dev/null
fi

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR/bin" "$OUT_DIR/runner" "$OUT_DIR/gradle"

# 1. Symlink top-level JDK directories & release metadata
for item in lib conf include jmods legal man release; do
  if [[ -e "$BASE_JDK/$item" ]]; then
    ln -s "$BASE_JDK/$item" "$OUT_DIR/$item"
  fi
done

# 2. Symlink all base JDK binaries (renaming javac -> javac.real)
for bin in "$BASE_JDK/bin"/*; do
  name="$(basename "$bin")"
  if [[ "$name" == "javac" ]]; then
    ln -s "$bin" "$OUT_DIR/bin/javac.real"
  else
    ln -s "$bin" "$OUT_DIR/bin/$name"
  fi
done

# 3. Install native mcj binary and one-shot Kotlin K2 runner
cp "$ROOT_DIR/build/mcj" "$OUT_DIR/bin/mcj"
chmod 755 "$OUT_DIR/bin/mcj"
cp "$ROOT_DIR/runner/McjKotlinRunner.java" "$OUT_DIR/runner/McjKotlinRunner.java"
[[ -f "$ROOT_DIR/runner/mcj-kotlin-runner.jar" ]] && cp "$ROOT_DIR/runner/mcj-kotlin-runner.jar" "$OUT_DIR/runner/mcj-kotlin-runner.jar"
[[ -f "$ROOT_DIR/runner/McjJUnitRunner.java" ]] && cp "$ROOT_DIR/runner/McjJUnitRunner.java" "$OUT_DIR/runner/McjJUnitRunner.java"
[[ -f "$ROOT_DIR/runner/mcj-junit-runner.jar" ]] && cp "$ROOT_DIR/runner/mcj-junit-runner.jar" "$OUT_DIR/runner/mcj-junit-runner.jar"

# 4. Install drop-in `javac` wrapper backed by native `mcj`
cat > "$OUT_DIR/bin/javac" <<'SHIM_EOF'
#!/usr/bin/env bash
set -euo pipefail

BIN_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MCJ_BIN="$BIN_DIR/mcj"
REAL_JAVAC="$BIN_DIR/javac.real"

# Set MCJ_STRICT=1 to never fall back to javac.real
# Set MCJ_VERBOSE=1 to log mcj/fallback decisions and timing
# Set MCJ_BYPASS=1 to pass straight through to javac.real
MCJ_STRICT="${MCJ_STRICT:-0}"
MCJ_VERBOSE="${MCJ_VERBOSE:-0}"
MCJ_BYPASS="${MCJ_BYPASS:-0}"

if [[ "$MCJ_BYPASS" == "1" ]]; then
  exec "$REAL_JAVAC" "$@"
fi

# Pass version / help queries through to javac.real so Gradle/Maven/scripts see expected JDK version strings
if [[ $# -eq 0 ]]; then
  exec "$REAL_JAVAC"
fi
for arg in "$@"; do
  case "$arg" in
    -version|--version|-fullversion|--full-version|-help|--help|-X|-J-version)
      exec "$REAL_JAVAC" "$@"
      ;;
  esac
done

# Detect flags that require real javac (annotation processors, JPMS modules, native headers, etc.)
NEED_FALLBACK=false
FALLBACK_REASON=""
HAS_ANDROID_CP=false
JAVA_COUNT=0
MCJ_ARGS=()

# Expand @argfiles for inspection while preserving original "$@" for fallback
INSPECT_ARGS=()
for arg in "$@"; do
  if [[ "$arg" == @* && -f "${arg#@}" ]]; then
    while IFS= read -r line || [[ -n "$line" ]]; do
      for tok in $line; do
        # Strip surrounding quotes if present
        tok="${tok#\"}"
        tok="${tok%\"}"
        [[ -n "$tok" ]] && INSPECT_ARGS+=("$tok")
      done
    done < "${arg#@}"
  else
    INSPECT_ARGS+=("$arg")
  fi
done

i=0
N=${#INSPECT_ARGS[@]}
while (( i < N )); do
  a="${INSPECT_ARGS[$i]}"
  case "$a" in
    -processor|-processorpath|--processor-path|--processor-module-path|-h|-s|--module-path|-p|--upgrade-module-path|--module-source-path|--add-exports|--add-opens|--add-modules|--patch-module|--limit-modules|--system|-A*)
      NEED_FALLBACK=true
      FALLBACK_REASON="$a"
      break
      ;;
    -proc:only)
      NEED_FALLBACK=true
      FALLBACK_REASON="$a"
      break
      ;;
    -cp|-classpath|--class-path)
      if (( i + 1 < N )); then
        cp_val="${INSPECT_ARGS[$((i+1))]}"
        [[ "$cp_val" == *android.jar* ]] && HAS_ANDROID_CP=true
        MCJ_ARGS+=("-cp" "$cp_val")
        ((i += 2))
        continue
      fi
      ;;
    -d)
      if (( i + 1 < N )); then
        MCJ_ARGS+=("-d" "${INSPECT_ARGS[$((i+1))]}")
        ((i += 2))
        continue
      fi
      ;;
    -source|-target|--release|-release|-encoding|-sourcepath|--source-path|-bootclasspath|-endorseddirs|-extdirs)
      if (( i + 1 < N )); then
        ((i += 2))
        continue
      fi
      ;;
    -g|-g:*|-nowarn|-deprecation|-parameters|-proc:none|-Werror|-verbose|-Xlint|-Xlint:*|-Xmaxerrs|-Xmaxwarns|-Xdiags:*|-J*)
      if [[ "$a" == "-Xmaxerrs" || "$a" == "-Xmaxwarns" ]]; then
        ((i += 2))
        continue
      fi
      ((i += 1))
      continue
      ;;
    *module-info.java|*package-info.java)
      NEED_FALLBACK=true
      FALLBACK_REASON="$a"
      break
      ;;
    *.java)
      JAVA_COUNT=$((JAVA_COUNT + 1))
      MCJ_ARGS+=("$a")
      ;;
    -*)
      # Unknown flag: fall back safely unless strict
      NEED_FALLBACK=true
      FALLBACK_REASON="unknown flag $a"
      break
      ;;
    *)
      MCJ_ARGS+=("$a")
      ;;
  esac
  ((i += 1))
done

if (( JAVA_COUNT == 0 )) && [[ "$NEED_FALLBACK" == false ]]; then
  NEED_FALLBACK=true
  FALLBACK_REASON="no .java inputs"
fi

if [[ "$NEED_FALLBACK" == true ]]; then
  if [[ "$MCJ_STRICT" == "1" ]]; then
    echo "[mcj-javac] strict mode refused fallback ($FALLBACK_REASON)" >&2
    exit 1
  fi
  [[ "$MCJ_VERBOSE" == "1" ]] && echo "[mcj-javac] fallback -> javac.real ($FALLBACK_REASON)" >&2
  exec "$REAL_JAVAC" "$@"
fi

EXTRA_FLAGS=()
# Don't inject android.jar when caller didn't pass android.jar unless MCJ_AUTO_ANDROID=1
if [[ "$HAS_ANDROID_CP" == false && "${MCJ_AUTO_ANDROID:-0}" != "1" ]]; then
  EXTRA_FLAGS+=("--no-android")
fi
if [[ "$MCJ_VERBOSE" == "1" ]]; then
  EXTRA_FLAGS+=("--stats")
fi

# Ensure mcj sees this JDK's jmods/java.base.jmod
export JAVA_HOME="$(cd "$BIN_DIR/.." && pwd)"

if "$MCJ_BIN" "${EXTRA_FLAGS[@]}" "${MCJ_ARGS[@]}"; then
  exit 0
else
  rc=$?
  if [[ "$MCJ_STRICT" == "1" ]]; then
    exit "$rc"
  fi
  [[ "$MCJ_VERBOSE" == "1" ]] && echo "[mcj-javac] mcj exited $rc, falling back -> javac.real" >&2
  exec "$REAL_JAVAC" "$@"
fi
SHIM_EOF
chmod 755 "$OUT_DIR/bin/javac"

# 5. Install `kotlinc` drop-in wrapper backed by native `mcj` (+ automatic one-shot K2 handoff)
cat > "$OUT_DIR/bin/kotlinc" <<'KT_EOF'
#!/usr/bin/env bash
set -euo pipefail
BIN_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
export JAVA_HOME="$(cd "$BIN_DIR/.." && pwd)"
exec "$BIN_DIR/mcj" --no-android "$@"
KT_EOF
chmod 755 "$OUT_DIR/bin/kotlinc"

# 6. Install `mcj-d8` drop-in helper (accepts d8 --output <dir> <classes...>)
cat > "$OUT_DIR/bin/mcj-d8" <<'D8_EOF'
#!/usr/bin/env bash
set -euo pipefail

BIN_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MCJ_BIN="$BIN_DIR/mcj"

OUT_DIR="."
INPUTS=()
STATS=()
while [[ $# -gt 0 ]]; do
  case "$1" in
    --output|-o) OUT_DIR="$2"; shift 2 ;;
    --lib|--classpath|--min-api|--main-dex-list|--main-dex-rules) shift 2 ;;
    --debug|--release|--no-desugaring|--intermediate|--file-per-class) shift ;;
    --stats) STATS=("--stats"); shift ;;
    *) INPUTS+=("$1"); shift ;;
  esac
done

OUT_DEX="$OUT_DIR"
if [[ "$OUT_DEX" != *.dex ]]; then
  mkdir -p "$OUT_DEX"
  OUT_DEX="$OUT_DEX/classes.dex"
fi

exec "$MCJ_BIN" dex "${STATS[@]}" "${INPUTS[@]}" -o "$OUT_DEX"
D8_EOF
chmod 755 "$OUT_DIR/bin/mcj-d8"

# 6. Install Gradle init script so Gradle JavaCompile tasks fork to mcj-jdk/bin/javac
cat > "$OUT_DIR/gradle/mcj-init.gradle" <<'GRADLE_EOF'
// Usage: ./gradlew -I "$JAVA_HOME/gradle/mcj-init.gradle" <tasks>
// Forces Gradle JavaCompile tasks to fork to mcj's drop-in javac binary.
def mcjJavac = System.getenv("JAVA_HOME") ? new File(System.getenv("JAVA_HOME"), "bin/javac") : null
if (mcjJavac != null && mcjJavac.isFile()) {
    allprojects {
        tasks.withType(JavaCompile).configureEach {
            options.fork = true
            options.forkOptions.executable = mcjJavac.absolutePath
        }
    }
}
GRADLE_EOF

# 7. Install env.sh activation script
cat > "$OUT_DIR/env.sh" <<'ENV_EOF'
# Source this file to drop mcj-jdk in place of your system JDK:
#   source /path/to/mcj-jdk/env.sh
_mcj_jdk_dir="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
export JAVA_HOME="$_mcj_jdk_dir"
case ":$PATH:" in
  *":$_mcj_jdk_dir/bin:"*) ;;
  *) export PATH="$_mcj_jdk_dir/bin:$PATH" ;;
esac
unset _mcj_jdk_dir
ENV_EOF

echo "Packaged mcj-jdk at: $OUT_DIR"
echo "  Base JDK: $BASE_JDK"
echo "  Activate: source $OUT_DIR/env.sh"

if [[ -n "$TAR_OUT" ]]; then
  mkdir -p "$(dirname "$TAR_OUT")"
  tar -czf "$TAR_OUT" -C "$(dirname "$OUT_DIR")" "$(basename "$OUT_DIR")"
  echo "  Tarball:  $TAR_OUT ($(du -h "$TAR_OUT" | cut -f1))"
fi
