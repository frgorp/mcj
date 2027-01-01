#!/usr/bin/env bash
# Linux x86-64. JAVA_HOME must run D8. Set D8_JAR and ANDROID_JAR; optionally
# D8_JDK_HOME to test a JDK library too, or D8_AOT_BIN to reuse the native wrapper.
set -euo pipefail
umask 077
for key in D8_JAR ANDROID_JAR; do
    if [[ -z ${!key:-} || ! -f ${!key} ]]; then
        echo "SKIP: set $key to run the native D8 snapshot test"
        exit 0
    fi
done
root=$(cd "$(dirname "$0")/../.." && pwd)
t=$(mktemp -d "${TMPDIR:-/tmp}/nos-aot.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export MCJ_CACHE_DIR="${MCJ_CACHE_DIR:-$t/cache}" MCJ_RUNTIME_DIR="${MCJ_RUNTIME_DIR:-$root/src/native/runtime}"
unset _JAVA_OPTIONS JAVA_TOOL_OPTIONS JDK_JAVA_OPTIONS JDK_JAVAC_OPTIONS CLASSPATH
jdk=${JAVA_HOME:+$JAVA_HOME/bin/}
mcj=${MCJ:-$root/build/mcj}
nos=$(realpath "${NOS:-$root/build/mcj-nos}")
d8=$(realpath "$D8_JAR")
android=$(realpath "$ANDROID_JAR")
extra=()
if [[ -n ${D8_JDK_HOME:-} ]]; then extra+=("$(realpath "$D8_JDK_HOME")"); fi
bin=${D8_AOT_BIN:-}
if [[ -z $bin ]]; then
    nice -n19 "${jdk}javac" --release 17 -Xlint:all -Werror -cp "$d8" -d "$t/wrapper" \
        "$root/runner/McjNosAotD8Zygote.java"
    "${jdk}jar" cf "$t/wrapper.jar" -C "$t/wrapper" .
    bin=$t/d8
    nice -n19 "$mcj" aot --main McjNosAotD8Zygote --no-android --no-bake-plugins \
        -O1 -j4 --gc=stw "$t/wrapper.jar" "$d8" -o "$bin"
fi
bin=$(realpath "$bin")
nice -n19 "${jdk}javac" --release 17 -d "$t/classes" "$root"/tests/fixtures/{CoreTest,OopAndLambdaTest}.java
"${jdk}jar" cf "$t/app.jar" -C "$t/classes" .
cd "$t"
nice -n19 python3 -I - "$nos" "$bin" "${jdk}java" "$d8" "$android" "${extra[@]}" <<'PY'
import ctypes, hashlib, statistics, subprocess, sys, time
from pathlib import Path

nos, binary, java, tool, *libraries = sys.argv[1:]
# Adopt any orphaned descendants, so residual children also fail this test.
assert ctypes.CDLL(None).prctl(36, 1, 0, 0, 0) == 0  # PR_SET_CHILD_SUBREAPER
cwd = Path.cwd()


def run(args, directory=cwd, data=b'', fail=False):
    start = time.perf_counter()
    result = subprocess.run(args, input=data, cwd=directory, capture_output=True, timeout=90)
    elapsed = (time.perf_counter() - start) * 1000
    assert not Path('/proc/thread-self/children').read_text().strip(), 'leaked child'
    if fail:
        assert result.returncode > 0 and result.stderr, result
    else:
        assert result.returncode == 0, result
    return elapsed


def measure(args, directory, digest, data=b'', output=None):
    timings = []
    for _ in range(5):
        dex = (output or directory) / 'classes.dex'
        dex.unlink(missing_ok=True)
        timings.append(run(args, directory, data))
        actual = hashlib.sha256(dex.read_bytes()).hexdigest()
        assert actual == digest, (args, digest, actual)
    return statistics.median(timings)


for index, lib in enumerate(libraries):
    base = cwd / ('jdk' if index else 'android')
    a, b, cold, stock = [base / name for name in ('out/A', 'out/B', 'cold', 'stock')]
    for path in (a, b, cold, stock):
        path.mkdir(parents=True)
    options = ['--min-api', '26', '--output', '.']
    for path in (a, b):
        (path / 'args').write_text('\n'.join([*options, '../../../app.jar']) + '\n')
    cli = ['--lib', lib, *options, '../../app.jar']
    run([java, '-XX:-UsePerfData', '-cp', tool, 'com.android.tools.r8.D8', *cli], stock)
    digest = hashlib.sha256((stock / 'classes.dex').read_bytes()).hexdigest()
    sizes = []
    for arena in ('100M', '1G'):
        image, ready = base / arena, base / (arena + '.ready')
        exe = [binary, '--mcj-gc-arena=' + arena]
        cold_ms = measure([*exe, *cli], cold, digest)
        run([nos, 'checkpoint', image, '--timeout-ms', '60000', '--wait-stdin', ready,
             '--', *exe, '--checkpoint', ready, '--lib', lib])
        size = sum(p.stat().st_size for p in image.iterdir() if p.is_file())
        sizes.append(size)
        assert 0 < size < 100_000_000, sizes
        restore = [nos, 'restore', image]
        explicit_ms = measure([*restore, '--cwd', a], cwd, digest, b'@args\n', output=a)
        inherited_ms = measure([*restore, '--inherit-cwd'], b, digest, b'@args\n')
        run([*restore, '--cwd', a], data=b'@missing\n', fail=True)
        run([*restore, '--cwd', a], data=b'invalid\n', fail=True)
        print(f'{base.name} {arena}: image={size} B, cold={cold_ms:.1f} ms, '
              f'--cwd={explicit_ms:.1f} ms, --inherit-cwd={inherited_ms:.1f} ms, sha256={digest}')
    # The uncommitted part of the larger GC reservation must not enter the image.
    assert sizes[1] < sizes[0] + 8_000_000, sizes
print('PASS: native D8 snapshots, cross-directory restores and cold/stock DEX parity')
PY
