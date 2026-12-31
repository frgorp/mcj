#!/usr/bin/env bash
# Check jar invalidation on a single restored worker. --standalone tests the same Java
# harness directly via stdin/stdout without a checkpoint or pool binary.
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
echo 'package lib; public class Dep { public static final String ID = "REV1"; }' > Dep.java
run "$jdk/bin/javac" "${flags[@]/#/-J}" -d worker "$here/../../runner/McjNosToolWorker.java" Dep.java
mv worker/lib dep/
run python3 - "$nos" "$jdk/bin/java" "${1:-}" "${flags[@]}" <<'PY'
import io, os, struct, subprocess, sys, time, zipfile
from pathlib import Path

nos, java, mode, *flags = sys.argv[1:]
worker = [java, '-Xmx256m', *flags, '-cp', str(Path('worker').absolute()),
          'McjNosToolWorker', 'ready', '--cache-jars']
standalone = mode == '--standalone'
if standalone:
    proc = subprocess.Popen(worker, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
else:
    subprocess.run([nos, 'checkpoint', 'im', '--wait-stdin', 'ready', '--', *worker],
                   check=True, timeout=30)
    proc = subprocess.Popen([nos, 'pool', 'start', 'im', '-W', '1', '--idle-timeout', '30'])

cwd = Path('job dir').absolute()
jar = cwd / 'dep.jar'
dep = Path('dep/lib/Dep.class').read_bytes()

def archive(revision):
    dest = io.BytesIO()
    with zipfile.ZipFile(dest, 'w') as z:
        z.writestr('lib/Dep.class', dep.replace(b'REV1', revision))
        if revision == b'REV4': z.comment = b'new size'
    return dest.getvalue()

def field(data):
    return struct.pack('>I', len(data)) + data

def compile(revision, out):
    args = ['-proc:none', '-d', out, 'Use.java']
    env = 'CLASSPATH=dep.jar'
    if standalone:
        body = field(bytes(cwd)) + struct.pack('>I', 1) + field(env.encode()) + b'\0'.join(
            arg.encode() for arg in args) + b'\0'
        proc.stdin.write(field(body))
        proc.stdin.flush()
        size, = struct.unpack('>I', proc.stdout.read(4))
        reply = proc.stdout.read(size)
        assert reply == bytes(8), reply
        # Ensure this exercises actual jar reuse, not an always-cold compiler.
        assert any(fd.readlink() == jar for fd in Path(f'/proc/{proc.pid}/fd').iterdir())
    else:
        result = subprocess.run([nos, 'pool', 'run', 'im', '--cwd', cwd, '--env', env, '--', *args],
                                capture_output=True, timeout=15)
        assert (result.returncode, result.stdout, result.stderr) == (0, b'', b''), result
    assert revision in (cwd / out / 'Use.class').read_bytes(), f'stale jar: expected {revision!r}'

try:
    if not standalone:
        deadline = time.monotonic() + 10
        while subprocess.run([nos, 'pool', '--status', 'im'], capture_output=True, timeout=5).returncode:
            assert proc.poll() is None and time.monotonic() < deadline, 'pool failed to start'
            time.sleep(.02)
    (cwd / 'Use.java').write_text('class Use { String f() { return lib.Dep.ID; } }')
    jar.write_bytes(archive(b'REV1'))
    compile(b'REV1', 'first')
    compile(b'REV1', 'second')
    old = jar.stat()
    # In-place rewrite: same device, inode, size and millisecond; only mtime_ns differs.
    jar.write_bytes(archive(b'REV2'))
    stamp = old.st_mtime_ns ^ 1
    os.utime(jar, ns=(stamp, stamp))
    assert (jar.stat().st_ino, jar.stat().st_size, jar.stat().st_mtime_ns) == (old.st_ino, old.st_size, stamp)
    compile(b'REV2', 'rewrite')
    # Atomic replacement: same size and exact mtime, different inode.
    new = cwd / 'new.jar'
    new.write_bytes(archive(b'REV3'))
    os.utime(new, ns=(stamp, stamp))
    new.replace(jar)
    assert jar.stat().st_ino != old.st_ino and jar.stat().st_size == old.st_size
    compile(b'REV3', 'replace')
    # In-place rewrite with a changed size, preserving mtime.
    jar.write_bytes(archive(b'REV4'))
    os.utime(jar, ns=(stamp, stamp))
    compile(b'REV4', 'resize')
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
print('PASS: javac jar cache (mtime_ns, inode, size)')
PY
