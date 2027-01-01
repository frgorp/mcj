#!/usr/bin/env bash
# Exercise a single resident native javac over mcj-nos pool --exec on Linux.
# Set JDK23 or JAVA_HOME. Supply JAVAC_WORKER_BIN to test an existing executable.
# To include fixed providers in a build, replace --no-bake-plugins below with
# one --seal-plugins <jar> per plugin; processor use is outside this plain test.
set -euo pipefail
umask 077
root=$(cd "$(dirname "$0")/../.." && pwd)
unset _JAVA_OPTIONS JAVA_TOOL_OPTIONS JDK_JAVA_OPTIONS JDK_JAVAC_OPTIONS CLASSPATH
jdk=
for candidate in "${JDK23:-}" "${JDK_HOME:-}" "${JAVA_HOME:-}" /usr/lib/jvm/java-23-openjdk-*; do
    [[ -f "$candidate/jmods/jdk.compiler.jmod" && -x "$candidate/bin/javac" ]] || continue
    if [[ $("$candidate/bin/javac" -version 2>&1) =~ ^javac\ 23([.+-]|$) ]]; then
        jdk=$(realpath "$candidate")
        break
    fi
done
if [[ -z $jdk ]]; then
    echo 'SKIP: javac AOT pool requires JDK 23 with jmods/jdk.compiler.jmod (set JDK23)'
    exit 0
fi

t=$(mktemp -d "${TMPDIR:-/tmp}/javac-aot.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export JAVA_HOME="$jdk" MCJ_CACHE_DIR="${MCJ_CACHE_DIR:-$t/cache}"
export MCJ_RUNTIME_DIR="${MCJ_RUNTIME_DIR:-$root/src/native/runtime}"
nos=$(realpath "${NOS:-$root/build/mcj-nos}")
worker=${JAVAC_WORKER_BIN:-}
if [[ -z $worker ]]; then
    nice -n19 "$jdk/bin/javac" --release 17 -Xlint:all -Werror -d "$t/worker" \
        "$root/runner/McjNosToolWorker.java"
    "$jdk/bin/jar" cf "$t/worker.jar" -C "$t/worker" .
    worker="$t/javac_worker"
    nice -n19 "${MCJ:-$root/build/mcj}" aot --jdk-home "$jdk" --no-android --no-bake-plugins \
        --release-version 23 --gc=stw -O1 -j4 --main McjNosToolWorker \
        --keep com.sun.tools.javac.resources.compiler \
        --keep com.sun.tools.javac.resources.javac \
        --keep com.sun.tools.javac.resources.launcher \
        --keep com.sun.tools.javac.resources.ct \
        --keep com.sun.tools.javac.resources.version \
        --keep com.sun.tools.javac.platform.JDKPlatformProvider \
        "$t/worker.jar" -o "$worker"
fi
worker=$(realpath "$worker")
cd "$t"
mkdir state
cp "$root"/tests/fixtures/{CoreTest,OopAndLambdaTest}.java .
echo 'package lib; public class Dep { public static final String ID = "revA"; }' > Dep.java
nice -n19 "$jdk/bin/javac" --release 17 -proc:none -d dep Dep.java

nice -n19 python3 -I - "$nos" "$worker" "$jdk/bin/javac" <<'PY'
import hashlib, os, re, subprocess, sys, time, zipfile
from pathlib import Path

nos, worker, javac = sys.argv[1:]
cwd = Path.cwd()
release = ['--release', '17']
dep = Path('dep/lib/Dep.class').read_bytes()


def archive(path, revision):
    with zipfile.ZipFile(path, 'w') as z:
        z.writestr('lib/Dep.class', dep.replace(b'revA', revision))


def hashes(out):
    return {str(p.relative_to(out)): hashlib.sha256(p.read_bytes()).hexdigest()
            for p in out.rglob('*.class')}


def pool(action, *args):
    return subprocess.run([nos, 'pool', action, 'state', *args], capture_output=True, timeout=30)


def idle():
    global pid, jmods
    child, = Path(f'/proc/{server.pid}/task/{server.pid}/children').read_text().split()
    assert pid in (None, child), ('worker restarted', pid, child)
    pid = child
    proc = Path('/proc') / pid
    modules = set()
    for fd in (proc / 'fd').iterdir():
        try:
            target = os.readlink(fd)
        except FileNotFoundError:
            continue
        assert not re.search(r'(\.jar|/ct\.sym)( \(deleted\))?$', target, re.I), (fd, target)
        if target.endswith('.jmod'):
            assert target not in modules, ('duplicate jrt descriptor', target)
            modules.add(target)
    # The runtime's shared, non-closable jrt filesystem owns the JDK modules.
    # They may stay open, unlike classpath JARs, but must not grow per job.
    if jmods is None:
        jmods = modules
    assert modules == jmods, (modules ^ jmods)
    status = (proc / 'status').read_text()
    return tuple(int(re.search(rf'^{field}:\s+(\d+) kB', status, re.M)[1])
                 for field in ('VmRSS', 'VmHWM'))


def check(args, delta, *, error=False, expected=None):
    global stats, jobs
    jobs += 1
    out = Path(f'out{jobs}')
    if expected is None:
        ref = Path(f'ref{jobs}')
        jdk = subprocess.run([javac, '-d', ref, *args], capture_output=True, timeout=30)
        assert jdk.returncode == int(error) and not jdk.stdout, (args, jdk)
        assert (b'error:' in jdk.stderr) == error, jdk.stderr
        expected = (jdk.returncode, jdk.stderr, hashes(ref))
        assert error or expected[2], ('no reference classes', args)
    result = pool('run', '--cwd', cwd, '--', '-d', out, *args)
    assert not result.stdout, result
    diagnostic = result.stderr
    if delta is not None:
        trailer = re.search(rb'(?m)^CACHE hits=(\d+) misses=(\d+) evictions=(\d+) bytes=(\d+)\n\Z', diagnostic)
        assert trailer, result
        diagnostic = diagnostic[:trailer.start()]
        hits, misses, evicted, size = map(int, trailer.groups())
        assert (hits - stats[0], misses - stats[1]) == delta, (args, stats, trailer.groups())
        assert evicted == 0 and 0 < size <= 32 << 20, trailer.groups()
        stats = hits, misses
    actual = result.returncode, diagnostic, hashes(out)
    assert actual == expected, (args, expected, actual)
    samples.append(idle())
    return expected


def suite():
    # Both jars define lib.Dep: the first entry must win, even on cache hits.
    archive('A.jar', b'revA')
    archive('B.jar', b'revB')
    a = ['-proc:none', '-cp', 'A.jar:B.jar']
    b = ['-proc:none', '-cp', 'B.jar:A.jar']
    fixtures = ['CoreTest.java', 'OopAndLambdaTest.java']
    check(a + fixtures, (0, 2))
    check(release + b + fixtures, (2, 0))
    use = cwd / 'Use.java'
    use.write_text('class Use { String id = lib.Dep.ID; }\n')
    check(a + [use], (2, 0))
    check(b + [use], (2, 0))
    use.write_text('class Use { String id = ; }\n')
    for flags in ([], release):
        check(flags + a + [use], (2, 0), error=True)
    use.write_text('class Use { String id = lib.Dep.ID + " edited"; }\n')
    check(release + a + [use], (2, 0))
    # Replace A with the same size and mtime but a different file key.
    stamp = Path('A.jar').stat().st_mtime_ns
    archive('new.jar', b'revC')
    os.utime('new.jar', ns=(stamp, stamp))
    os.replace('new.jar', 'A.jar')
    check(release + a + [use], (1, 1))
    # In-place rewrite of B with unchanged size, inode and millisecond stamp.
    stamp = Path('B.jar').stat().st_mtime_ns ^ 1
    archive('B.jar', b'revD')
    os.utime('B.jar', ns=(stamp, stamp))
    check(b + [use], (1, 1))

    # Live directories and cached archives must maintain lookup order.
    check(['-proc:none', '-cp', 'dep:B.jar', '-encoding', 'UTF-8', '-sourcepath', 'dep',
           '-Xlint:all', '-XDuseUnsharedTable=true', '--add-exports',
           'java.base/jdk.internal.math=ALL-UNNAMED', use], (1, 0))
    check(['-proc:none', '-cp', 'B.jar:dep', use], (1, 0))
    with zipfile.ZipFile('mr.jar', 'w', compression=zipfile.ZIP_DEFLATED) as z:
        z.writestr('META-INF/MANIFEST.MF', 'Manifest-Version: 1.0\r\nMulti-Release: true\r\n\r\n')
        z.writestr('lib/Dep.class', dep)
        z.writestr('META-INF/versions/17/lib/Dep.class', dep.replace(b'revA', b'MR17'))
    Path('options').write_text('-proc:none -encoding UTF-8 --release 17 -cp mr.jar Use.java\n')
    check(['-J-Xmx256m', '@options'], (0, 1))
    check(['-proc:none', '--release', '11', '-cp', 'mr.jar', use], (1, 0))
    check(['-proc:none', '-cp', 'mr.jar', use], (1, 0))

    # Replay against the same two stock results, always into fresh output directories.
    cases = [a + [use], release + b + [use]]
    refs = [check(args, (2, 0)) for args in cases]
    for i in range(20):
        check(cases[i % 2], (2, 0), expected=refs[i % 2])
    # Allow GC sawtooth noise, but reject sustained growth by more than 32 MiB.
    for label, series in zip(('VmRSS', 'VmHWM'), zip(*samples[-20:])):
        print(f'{label} (KiB) over 20 jobs: first={series[0]} last={series[-1]} peak={max(series)}')
        assert max(series[10:]) <= max(series[:10]) + 32 * 1024, (label, series)


jobs = 0
for trace in (True, False):
    args = ['--mcj-gc-arena=100M', '--aot', '--warm-jdk', '--cache-jars', '--cache-max-mb', '32']
    if trace:
        args.append('--cache-stats')
    cmd = [nos, 'pool', 'start', 'state', '-W', '1', '--exec', worker]
    for arg in args:
        cmd.extend(['--exec-arg', arg])
    pid, jmods, stats, samples = None, None, (0, 0), []
    server = subprocess.Popen(cmd, start_new_session=True)
    try:
        deadline = time.monotonic() + 10
        while pool('--status').returncode:
            assert server.poll() is None and time.monotonic() < deadline, 'pool failed to start'
            time.sleep(.02)
        if trace:
            suite()
        else:
            check(['-proc:none', '-cp', 'A.jar', 'Use.java'], None)
    finally:
        try:
            pool('--shutdown').check_returncode()
            assert server.wait(timeout=10) == 0
        finally:
            if server.poll() is None:
                os.killpg(server.pid, 9)
                server.wait()
    assert pool('--status').returncode != 0 and not Path(f'/proc/{pid}').exists(), pid
print('PASS: resident AOT javac SHA-256, diagnostics, cache invalidation, idle FDs and shutdown')
PY
