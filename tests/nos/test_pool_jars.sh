#!/usr/bin/env bash
# Exercise one restored worker, or the same javac harness without a checkpoint
# or pool binary (--standalone). Run with JAVA_HOME set to the JDK under test.
set -euo pipefail
umask 077
here=$(cd "$(dirname "$0")" && pwd)
jdk=${JAVA_HOME:-$HOME/.cache/mulingo-toolchain/jdk-17}
t=$(mktemp -d "${TMPDIR:-/tmp}/nos-jars.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
nos=${NOS:-$here/../../build/mcj-nos}
if [[ ${1:-} != --standalone ]]; then nos=$(realpath "$nos"); fi
cd "$t"
run() { env -i PATH=/usr/bin:/bin HOME="$t" "$@"; }
flags=(-XX:-UsePerfData -XX:+DisableAttachMechanism -XX:+UseParallelGC -XX:ParallelGCThreads=2 -XX:CICompilerCount=2)
mkdir -p dep 'job dir' worker
run "$jdk/bin/javac" "${flags[@]/#/-J}" --release 17 -Xlint:all -Werror -d worker "$here/../../runner/McjNosToolWorker.java"
for name in A B C Dep; do
    echo "package lib; public class $name { public static final String ID = \"REV1\"; }" > "$name.java"
done
run "$jdk/bin/javac" "${flags[@]/#/-J}" --release 11 -d dep A.java B.java C.java Dep.java
run python3 - "$nos" "$jdk/bin/java" "${1:-}" "${flags[@]}" <<'PY'
import io, os, re, struct, subprocess, sys, time, zipfile
from pathlib import Path

nos, java, mode, *flags = sys.argv[1:]
worker = [java, '-Xmx256m', *flags, '-cp', str(Path('worker').absolute()),
          'McjNosToolWorker', 'ready', '--cache-jars', '--cache-max-mb', '1', '--cache-stats']
standalone = mode == '--standalone'
cwd = Path('job dir').absolute()
dep = Path('dep/lib/Dep.class').read_bytes()
stats = (0, 0, 0, 0)
worker_pid = None


def archive(revision, name=None, padding=0):
    dest = io.BytesIO()
    with zipfile.ZipFile(dest, 'w') as z:
        z.writestr('lib/Dep.class', dep.replace(b'REV1', revision))
        if name:
            z.write(f'dep/lib/{name}.class', f'lib/{name}.class')
        if padding:
            z.writestr('resource.bin', bytes(padding))
    return dest.getvalue()


def field(data):
    return struct.pack('>I', len(data)) + data


def request(args, cp):
    env = [] if cp is None else ['CLASSPATH=' + cp]
    if standalone:
        body = field(bytes(cwd)) + struct.pack('>I', len(env))
        body += b''.join(field(e.encode()) for e in env)
        body += b'\0'.join(arg.encode() for arg in args) + b'\0'
        proc.stdin.write(field(body))
        proc.stdin.flush()
        size, = struct.unpack('>I', proc.stdout.read(4))
        reply = proc.stdout.read(size)
        status, n = struct.unpack('>II', reply[:8])
        return status, reply[8:8+n], reply[8+n:]
    cmd = [nos, 'pool', 'run', 'im', '--cwd', cwd]
    for e in env:
        cmd += ['--env', e]
    result = subprocess.run([*cmd, '--', *args], capture_output=True, timeout=15)
    return result.returncode, result.stdout, result.stderr


def check_idle():
    global worker_pid
    if standalone:
        pid = proc.pid
    else:
        children = Path(f'/proc/{proc.pid}/task/{proc.pid}/children')
        pid, = map(int, children.read_text().split())
    assert worker_pid in (None, pid), (worker_pid, pid)
    worker_pid = pid
    for fd in Path(f'/proc/{pid}/fd').iterdir():
        try:
            target = os.readlink(fd)
        except FileNotFoundError:  # A transient VM descriptor closed during enumeration.
            continue
        assert not re.search(r'\.jar( \(deleted\))?$', target, re.I), (fd, target)


def job(*args, cp=None, delta=None, error=None):
    global stats
    status, out, err = request(args, cp)
    assert not out, (args, out)
    match = re.search(rb'(?m)^CACHE hits=(\d+) misses=(\d+) evictions=(\d+) bytes=(\d+)\n', err)
    assert match, (args, status, err)
    diagnostic = err[:match.start()] + err[match.end():]
    if error is None:
        assert status == 0 and not diagnostic, (args, status, diagnostic)
    else:
        assert status != 0 and error in diagnostic, (args, status, diagnostic)
    previous = stats
    stats = tuple(map(int, match.groups()))
    if delta is not None:
        assert (stats[0]-previous[0], stats[1]-previous[1]) == delta, (args, previous, stats, delta)
    assert stats[3] <= 1 << 20, stats
    check_idle()


def compile(out, expected, *args, expr='lib.Dep.ID', **kwargs):
    (cwd / 'Use.java').write_text('class Use { String f() { return ' + expr + '; } }')
    job('-proc:none', '-d', out, *args, 'Use.java', **kwargs)
    data = (cwd / out / 'Use.class').read_bytes()
    assert expected in data, (out, expected)
    return data


def targets():
    # Each target needs both jars, and lib.Dep is shadowed by the first entry.
    for name in 'ABC':
        (cwd / f'{name}.jar').write_bytes(archive(f'jar{name}'.encode(), name))
    compile('ab', b'REV1REV1jarA', '-cp', 'A.jar:B.jar', delta=(0, 2),
            expr='lib.A.ID + lib.B.ID + lib.Dep.ID')
    compile('bc', b'REV1REV1jarB', '-classpath', 'B.jar:C.jar', delta=(1, 1),
            expr='lib.B.ID + lib.C.ID + lib.Dep.ID')
    compile('ac', b'REV1REV1jarA', '--class-path', 'A.jar:C.jar', delta=(2, 0),
            expr='lib.A.ID + lib.C.ID + lib.Dep.ID')
    assert stats[2] == 0 and stats[3] > 0, stats
    # No optional adapters on this worker: failures stay local to one frame.
    job('--tool', 'unknown', error=b'unknown tool', delta=(0, 0))
    for tool in ('d8', 'fuse-javac-d8', 'turbine'):
        job('--tool', tool, error=b'missing or incompatible tool', delta=(0, 0))
    job('--tool', 'javac', '-proc:none', '-cp', 'A.jar:C.jar', '-d', 'explicit', 'Use.java', delta=(2, 0))
    assert (cwd / 'explicit/Use.class').read_bytes() == (cwd / 'ac/Use.class').read_bytes()
    # A compilation failure must neither leak a previous classpath nor flush the cache.
    (cwd / 'Use.java').write_text('class Use { lib.B missing; }')
    job('-proc:none', '-cp', 'C.jar:A.jar', 'Use.java', delta=(2, 0), error=b'lib.B')
    compile('ca', b'jarC', '--class-path=C.jar:A.jar', cp='B.jar', delta=(2, 0))
    os.link(cwd / 'B.jar', cwd / 'alias.jar')
    compile('alias', b'jarB', cp='alias.jar', delta=(1, 0))
    compile('dir-first', b'REV1', '-cp', '../dep:A.jar', delta=(1, 0))
    compile('dir-last', b'jarA', '-cp', 'A.jar:../dep', delta=(1, 0))
    # With no classpath, javac defaults to the launch classpath, not the job directory.
    (cwd / 'Use.java').write_text('class Use { McjNosToolWorker worker; }')
    job('-proc:none', '-d', 'default', 'Use.java', delta=(0, 0))


def options():
    (cwd / 'src #dir').mkdir()
    (cwd / 'src #dir/Extra.java').write_text('class Extra { static final String ID = "λ"; }', encoding='utf-8')
    (cwd / 'Use.java').write_text('class Use { String s = lib.Dep.ID + Extra.ID; }')
    (cwd / 'opts').mkdir()
    (cwd / 'opts/args').write_text('# ignored\n-proc:none -J-Xmx1g "@nested args"\nUse.java\n')
    (cwd / 'nested args').write_text(r'''--release 17 -encoding UTF-8 -Xlint:all -XDuseUnsharedTable=true
-sourcepath 'src #dir' -classpath A.jar
-d "out \"quoted\""
''')
    job('-J-XX:+PerfDisableSharedMem', '@opts/args', delta=(1, 0))
    data = (cwd / 'out "quoted"/Use.class').read_bytes()
    assert data[6:8] == b'\x00=' and 'jarAλ'.encode() in data
    # Exports from system modules are incompatible with --release.
    (cwd / 'Use.java').write_text('class Use { jdk.internal.math.FloatingDecimal d; lib.A a; }')
    job('-proc:none', '-d', 'export', '--add-exports', 'java.base/jdk.internal.math=ALL-UNNAMED',
        '-cp', 'A.jar', 'Use.java', delta=(1, 0))
    (cwd / 'cycle').write_text('@./cycle')
    job('@cycle', error=b'argfile cycle')
    for i in range(100):
        (cwd / f'args{i}').write_text(f'@args{i+1}')
    job('@args0', error=b'argfile depth')
    job('@absent', error=b'absent')


def invalidate():
    jar = cwd / 'dep.jar'
    jar.write_bytes(archive(b'REV1'))
    compile('first', b'REV1', cp='dep.jar', delta=(0, 1))
    compile('second', b'REV1', cp='dep.jar', delta=(1, 0))
    old = jar.stat()
    # In-place rewrite: same device, inode, size and millisecond; only mtime_ns differs.
    jar.write_bytes(archive(b'REV2'))
    stamp = old.st_mtime_ns ^ 1
    os.utime(jar, ns=(stamp, stamp))
    assert (jar.stat().st_ino, jar.stat().st_size, jar.stat().st_mtime_ns) == (old.st_ino, old.st_size, stamp)
    compile('rewrite', b'REV2', cp='dep.jar', delta=(0, 1))
    # Atomic replacement: same size and exact mtime, different inode.
    new = cwd / 'new.jar'
    new.write_bytes(archive(b'REV3'))
    os.utime(new, ns=(stamp, stamp))
    new.replace(jar)
    replaced = jar.stat()
    assert replaced.st_ino != old.st_ino and replaced.st_size == old.st_size and replaced.st_mtime_ns == stamp
    compile('replace', b'REV3', cp='dep.jar', delta=(0, 1))
    # In-place rewrite with a changed size, preserving mtime.
    jar.write_bytes(archive(b'REV4', padding=42))
    os.utime(jar, ns=(stamp, stamp))
    assert jar.stat().st_ino == replaced.st_ino and jar.stat().st_size != old.st_size and jar.stat().st_mtime_ns == stamp
    compile('resize', b'REV4', cp='dep.jar', delta=(0, 1))


def manifests():
    with zipfile.ZipFile(cwd / 'implicit.jar', 'w') as z:
        z.writestr('META-INF/MANIFEST.MF', 'Manifest-Version: 1.0\r\nClass-Path: B.jar\r\n\r\n')
    compile('implicit', b'jarB', '-cp', 'implicit.jar')
    with zipfile.ZipFile(cwd / 'mr.jar', 'w') as z:
        z.writestr('META-INF/MANIFEST.MF', 'Manifest-Version: 1.0\r\nMulti-Release: true\r\n\r\n')
        z.writestr('lib/Dep.class', dep)
        z.writestr('META-INF/versions/09/lib/Dep.class', dep.replace(b'REV1', b'BAD9'))
        z.writestr('META-INF/versions/17/lib/Dep.class', dep.replace(b'REV1', b'MR17'))
        z.writestr('META-INF/versions/17/ext/Dep.class', dep.replace(b'lib/Dep', b'ext/Dep'))
    for out, release, expected in [('base', '11', b'REV1'), ('overlay', '17', b'MR17'), ('again', '11', b'REV1')]:
        compile(out, expected, '--release', release, '-cp', 'mr.jar')
    # A package introduced only by the overlay must disappear again under 11.
    compile('ext', b'REV1', '--release', '17', '-cp', 'mr.jar', expr='ext.Dep.ID', delta=(1, 0))
    job('-proc:none', '--release', '11', '-d', 'no-ext', '-cp', 'mr.jar', 'Use.java',
        error=b'package ext does not exist', delta=(1, 0))


def lru():
    # Two padded archives fit, three do not. Touch P so Q (not P) must be evicted.
    for name in 'PQR':
        (cwd / f'{name}.jar').write_bytes(archive(f'big{name}'.encode(), padding=400000))
    compile('pq', b'bigP', '-cp', 'P.jar:Q.jar', delta=(0, 2))
    assert stats[3] >= 800000, stats
    compile('p', b'bigP', '-cp', 'P.jar', delta=(1, 0))
    evictions = stats[2]
    compile('r', b'bigR', '-cp', 'R.jar', delta=(0, 1))
    assert stats[2] > evictions, stats
    compile('retained', b'bigP', '-cp', 'P.jar', delta=(1, 0))
    compile('evicted', b'bigQ', '-cp', 'Q.jar', delta=(0, 1))


if standalone:
    proc = subprocess.Popen(worker, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
else:
    subprocess.run([nos, 'checkpoint', 'im', '--wait-stdin', 'ready', '--', *worker],
                   check=True, timeout=30)
    proc = subprocess.Popen([nos, 'pool', 'start', 'im', '-W', '1', '--idle-timeout', '30'])
try:
    deadline = time.monotonic() + 10
    if standalone:
        while not Path('ready').exists():
            assert proc.poll() is None and time.monotonic() < deadline, 'worker failed to start'
            time.sleep(.02)
        check_idle()
    else:
        while subprocess.run([nos, 'pool', '--status', 'im'], capture_output=True, timeout=5).returncode:
            assert proc.poll() is None and time.monotonic() < deadline, 'pool failed to start'
            time.sleep(.02)
    assert not list(Path('.').glob('javac-*')), 'warmup scratch directory not removed'
    targets()
    options()
    invalidate()
    manifests()
    lru()
finally:
    try:
        if standalone:
            proc.stdin.close()
        else:
            subprocess.run([nos, 'pool', '--shutdown', 'im'], timeout=10, check=False)
        assert proc.wait(timeout=10) == 0
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
        raise
assert not Path(f'/proc/{worker_pid}').exists(), worker_pid
print('PASS: javac jar cache (cross-target reuse, no idle jar FDs, options, invalidation, manifests, LRU)')
PY
