#!/usr/bin/env bash
# Stateless native compiler: no pool server, ready marker or request framing.
set -euo pipefail
umask 077
root=$(cd "$(dirname "$0")/../.." && pwd)
unset _JAVA_OPTIONS JAVA_TOOL_OPTIONS JDK_JAVA_OPTIONS JDK_JAVAC_OPTIONS CLASSPATH
jdk=
for candidate in "${JDK23:-}" "${JDK_HOME:-}" "${JAVA_HOME:-}" /usr/lib/jvm/java-23-openjdk-*; do
    [[ -n $candidate && -f $candidate/jmods/jdk.compiler.jmod && -x $candidate/bin/javac ]] || continue
    if [[ $("$candidate/bin/javac" -version 2>&1) =~ ^javac\ 23([.+-]|$) ]]; then
        jdk=$(realpath "$candidate")
        break
    fi
done
if [[ -z $jdk ]]; then
    echo 'SKIP: one-shot AOT javac requires JDK 23 with jmods/jdk.compiler.jmod (set JDK23)'
    exit 0
fi

t=$(mktemp -d "${TMPDIR:-/tmp}/javac-oneshot.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export JAVA_HOME=$jdk MCJ_CACHE_DIR=${MCJ_CACHE_DIR:-$t/cache}
export MCJ_RUNTIME_DIR=${MCJ_RUNTIME_DIR:-$root/src/native/runtime}
mcj=$(realpath "${MCJ:-$root/build/mcj}")
cd "$t"
mkdir -p plugin/META-INF/services plain-dir
cat >Echo.java <<'JAVA'
import com.sun.source.util.JavacTask;
import com.sun.source.util.Plugin;
public final class Echo implements Plugin {
    public String getName() { return "Echo"; }
    public void init(JavacTask task, String... args) {
        System.out.print("plugin stdout");
        System.err.print("plugin stderr");
    }
}
JAVA
nice -n10 "$jdk/bin/javac" --release 17 -d plugin Echo.java
printf 'Echo\n' >plugin/META-INF/services/com.sun.source.util.Plugin
"$jdk/bin/jar" cf allowed.jar -C plugin .
cp allowed.jar unsealed.jar
printf 'different digest' >>unsealed.jar
cp "$root/tests/fixtures/CoreTest.java" .
printf 'public class Bad { int x = ; }\n' >Bad.java
nice -n10 "$jdk/bin/javac" --release 17 -Xlint:all -Werror -d worker "$root/runner/McjNosToolWorker.java"
"$jdk/bin/jar" cf worker.jar -C worker .
flags=(aot --jdk-home "$jdk" --no-android --release-version 23 --gc=stw -O1 -j"${MCJ_JOBS:-4}"
       --main McjNosToolWorker --keep com.sun.tools.javac.resources.compiler
       --keep com.sun.tools.javac.resources.javac --keep com.sun.tools.javac.resources.launcher
       --keep com.sun.tools.javac.resources.ct --keep com.sun.tools.javac.resources.version
       --keep com.sun.tools.javac.platform.JDKPlatformProvider)
nice -n10 "$mcj" "${flags[@]}" --no-bake-plugins worker.jar -o plain
nice -n10 "$mcj" "${flags[@]}" --seal-plugins allowed.jar worker.jar -o sealed

nice -n10 python3 -I - "$jdk/bin/javac" <<'PY'
import ctypes, hashlib, subprocess, sys
from pathlib import Path

assert ctypes.CDLL(None).prctl(36, 1, 0, 0, 0) == 0  # PR_SET_CHILD_SUBREAPER
javac = sys.argv[1]
source = Path('CoreTest.java')


def run(*args):
    # A one-shot process must not attempt even a single read of a frame length.
    with open('stdin', 'w+b') as f:
        f.write(b'not a request')
        f.seek(0)
        result = subprocess.run(args, stdin=f, capture_output=True, timeout=60)
        assert f.tell() == 0, args
    assert not Path('/proc/thread-self/children').read_text().strip(), 'leaked child'
    assert b'\0' not in result.stdout + result.stderr, result
    return result.returncode, result.stdout, result.stderr


def hashes(path):
    return {p.relative_to(path): hashlib.sha256(p.read_bytes()).digest() for p in Path(path).rglob('*.class')}


for i, (prefix, flags) in enumerate([
    (['--oneshot'], []),
    (['--aot', '--oneshot', '--'], ['--release', '17']),
    (['--aot', '--warm-jdk', '--cache-jars', '--', '--tool', 'javac'], ['-cp', '.', '-proc:none']),
    (['--oneshot', '--mode', 'javac', '--'], ['--release', '17']),
    (['--'], []),
]):
    ref, actual = f'ref{i}', f'actual{i}'
    assert run(javac, *flags, '-d', ref, source) == (0, b'', b'')
    got = run('./plain', *prefix, *flags, '-d', actual, source)
    assert got == (0, b'', b''), got
    assert hashes(ref) and hashes(ref) == hashes(actual), (prefix, flags, hashes(ref), hashes(actual))

bad = ['-d', 'invalid', Path('Bad.java').absolute()]
expected = run(javac, *bad)
assert expected[0] == 1 and expected[1] == b'' and b'error:' in expected[2]
assert run('./plain', '--oneshot', *bad) == expected
# JavaCompiler.run writes the version to the diagnostic stream, unlike the launcher.
rc, stdout, stderr = run('./plain', '--aot', '--', '-version')
assert rc == 0 and not stdout and stderr == run(javac, '-version')[1], (rc, stdout, stderr)

# A normal directory is permitted, but a directory containing services, or an
# archive differing from the sealed bytes, must fail even before javac runs.
base = ['./sealed', '--aot', '--cache-jars', '--oneshot', '--', '-cp', '.', '--release', '17']
plugin = run(*base, '-processorpath', 'allowed.jar', '-Xplugin:Echo', '-d', 'echo', source)
assert plugin == (0, b'plugin stdout', b'plugin stderr'), plugin
assert hashes('echo') == hashes('ref1')
for cmd in (base, ['./plain', '--oneshot', '-proc:none']):
    assert run(*cmd, '-processorpath', 'plain-dir', '-d', 'skip', source) == (0, b'', b'')
    for unsealed in ('unsealed.jar', 'plugin'):
        Path('args').write_text(f'--processor-path={unsealed}\n-d\nrefused\nCoreTest.java\n')
        rc, out, err = run(*cmd, '@args')
        assert rc > 0 and not out and str(Path(unsealed).absolute()).encode() in err, (rc, out, err)
        assert b'--seal-plugins' in err and not hashes('refused')
print('PASS: one-shot javac SHA-256 parity, exit status, raw stdio and sealed processor paths')
PY
