#!/usr/bin/env bash
# Live, single-worker mcj-nos pool parity and latency test. Set JAVA_HOME to a
# JDK compatible with both tools, D8_JAR, ANDROID_JAR and TURBINE to their JARs,
# and optionally NOS to the mcj-nos executable (default: build/mcj-nos).
set -euo pipefail
umask 077
for key in JAVA_HOME D8_JAR ANDROID_JAR TURBINE; do
    if [[ -z ${!key:-} ]]; then
        echo "SKIP: set $key to run the fused pool test"
        exit 0
    fi
done
repo=$(cd "$(dirname "$0")/../.." && pwd)
nos=$(realpath "${NOS:-$repo/build/mcj-nos}")
jdk=$(realpath "$JAVA_HOME")
d8=$(realpath "$D8_JAR")
android=$(realpath "$ANDROID_JAR")
turbine=$(realpath "$TURBINE")
t=$(mktemp -d "${TMPDIR:-/tmp}/nos-fused.XXXXXXXX")
cleanup() {
    if [[ -d $t/im ]]; then timeout 10 "$nos" pool --shutdown "$t/im" >/dev/null 2>&1 || true; fi
    rm -rf "$t"
}
trap cleanup EXIT
cd "$t"
run() { env -i PATH=/usr/bin:/bin HOME="$t" TZ=UTC "$@"; }
flags=(-XX:-UsePerfData -XX:+DisableAttachMechanism -XX:+UseParallelGC -XX:ParallelGCThreads=2 -XX:CICompilerCount=2)
mkdir worker 'job dir'
# Explode tool classes so the application class loader itself holds no JAR FDs.
unzip -q "$d8" -d d8
unzip -q "$turbine" -d turbine
run "$jdk/bin/javac" "${flags[@]/#/-J}" --release 17 -Xlint:all -Werror -cp "$d8:$turbine" -d worker \
    "$repo"/runner/McjNos{ToolWorker,D8Bridge,MultiWorker}.java

# Reference packaging of stock javac output. Use the JDK ZIP writer so even
# the local and central header encodings are covered by the whole-JAR hashes.
cat > Pack.java <<'JAVA'
import java.nio.file.*;
import java.util.zip.*;
class Pack {
    public static void main(String[] args) throws Exception {
        Path root = Path.of(args[0]);
        try (var out = new ZipOutputStream(Files.newOutputStream(Path.of(args[1])));
             var files = Files.walk(root)) {
            for (Path path : files.filter(Files::isRegularFile).sorted().toList()) {
                byte[] data = Files.readAllBytes(path);
                var entry = new ZipEntry(root.relativize(path).toString());
                entry.setTime(315532800000L); // 1980-01-01 UTC, no extra fields
                entry.setMethod(ZipEntry.STORED);
                entry.setSize(data.length);
                var crc = new CRC32();
                crc.update(data);
                entry.setCrc(crc.getValue());
                out.putNextEntry(entry);
                out.write(data);
                out.closeEntry();
            }
        }
    }
}
JAVA
run "$jdk/bin/javac" "${flags[@]/#/-J}" --release 17 Pack.java
run python3 - "$nos" "$jdk" "$d8" "$turbine" "$android" "${flags[@]}" <<'PY'
import hashlib, os, re, statistics, subprocess, sys, time, zipfile
from pathlib import Path

nos, jdk, d8_jar, turbine_jar, android, *flags = sys.argv[1:]
cwd = Path('job dir').absolute()
(cwd / 'android.jar').symlink_to(android)
java = [jdk + '/bin/java', *flags]
javac = [jdk + '/bin/javac', *['-J' + f for f in flags]]
d8 = [*java, '-cp', d8_jar, 'com.android.tools.r8.D8']
turbine = [*java, '-cp', turbine_jar, 'com.google.turbine.main.Main']
worker = [*java, '-Xmx1g', '-cp', 'worker:d8:turbine', 'McjNosToolWorker', 'ready',
          '--cache-jars', '--cache-max-mb', '256', '--cache-stats']
dex_opts = ['--lib', 'android.jar', '--classpath', 'deps.jar', '--intermediate',
            '--file-per-class-file', '--min-api', '29']
stats = (0, 0, 0, 0)
worker_pid = None


def stock(*args):
    start = time.perf_counter()
    result = subprocess.run(args, cwd=cwd, capture_output=True, timeout=60)
    elapsed = time.perf_counter() - start
    assert result.returncode == 0, result
    return elapsed


def parity(expected, actual):
    def sha(path):
        return hashlib.sha256((cwd / path).read_bytes()).hexdigest()
    ref, got = sha(expected), sha(actual)
    assert ref == got, (expected, ref, actual, got)


def check_idle():
    global worker_pid
    children = Path(f'/proc/{pool.pid}/task/{pool.pid}/children')
    pid, = map(int, children.read_text().split())
    assert worker_pid in (None, pid), (worker_pid, pid)
    worker_pid = pid
    for fd in Path(f'/proc/{pid}/fd').iterdir():
        try:
            target = os.readlink(fd)
        except FileNotFoundError:  # transient VM descriptor
            continue
        assert not re.search(r'(?:\.jar|/ct\.sym)( \(deleted\))?$', target, re.I), (fd, target)


def job(tool, *args, hits=0, misses=None, error=False):
    global stats
    start = time.perf_counter()
    result = subprocess.run([nos, 'pool', 'run', 'im', '--cwd', cwd, '--', '--tool', tool, *args],
                            capture_output=True, timeout=60)
    elapsed = time.perf_counter() - start
    assert (result.returncode != 0) == error, result
    match = re.search(rb'(?m)^CACHE hits=(\d+) misses=(\d+) evictions=(\d+) bytes=(\d+)$', result.stderr)
    assert match, result
    if error:
        assert result.stderr[:match.start()].strip(), result
    prev = stats
    stats = tuple(map(int, match.groups()))
    assert stats[0] - prev[0] >= hits and stats[3] <= 256 << 20, (tool, prev, stats)
    if misses is not None:
        assert stats[1] - prev[1] == misses, (tool, prev, stats)
    check_idle()
    return elapsed


def single_tools():
    (cwd / 'Dep.java').write_text('package lib; public class Dep { public static final String REV = "REV1"; }')
    stock(*javac, '--release', '17', '-d', 'dep', 'Dep.java')
    with zipfile.ZipFile(cwd / 'deps.jar', 'w') as z:
        z.write(cwd / 'dep/lib/Dep.class', 'lib/Dep.class')
    (cwd / 'Sibling.java').write_text('package app; public class Sibling extends lib.Dep {}')
    args = ['-proc:none', '--release', '17', '-cp', 'deps.jar', 'Sibling.java']
    stock(*javac, '-d', 'ref', *args)
    job('javac', '-d', 'out', *args, misses=1)
    parity('ref/app/Sibling.class', 'out/app/Sibling.class')
    with zipfile.ZipFile(cwd / 'siblings.jar', 'w') as z:
        z.write(cwd / 'ref/app/Sibling.class', 'app/Sibling.class')

    # First D8 job must hit javac's deps.jar; only android.jar should be cold.
    args = [*dex_opts, '--output', 'single.dex.jar', 'ref/app/Sibling.class']
    (cwd / 'd8.args').write_text('\n'.join(args) + '\n')
    stock(*d8, *args)
    (cwd / 'single.dex.jar').rename(cwd / 'ref.dex.jar')
    job('d8', '@d8.args', hits=1, misses=1)
    parity('ref.dex.jar', 'single.dex.jar')

    (cwd / '# source dir').mkdir()
    (cwd / '# source dir/Sibling.java').symlink_to('../Sibling.java')
    (cwd / 't.params').write_text("--classpath\n'deps.jar'\n'@nested args'\n--output\nt.jar\n")
    (cwd / 'nested args').write_text('--sources\n# source dir/Sibling.java\n--javacopts\n--release\n17\n--\n')
    (cwd / 'cycle').write_text('@./cycle\n')
    job('turbine', '@cycle', error=True)
    stock(*turbine, '@t.params')
    (cwd / 't.jar').rename(cwd / 'ref.t.jar')
    job('turbine', '@t.params', hits=1, misses=0)
    parity('ref.t.jar', 't.jar')
    # The header JAR supplies lib.Dep as a transitive stub rather than a .class.
    (cwd / 'Child.java').write_text('package app; public class Child extends Sibling {}')
    args = ['--classpath', 't.jar', '--sources', 'Child.java', '--javacopts', '--release',
            '17', '--', '--output', 'child.jar']
    stock(*turbine, *args)
    (cwd / 'child.jar').rename(cwd / 'ref.child.jar')
    job('turbine', *args, misses=1)
    parity('ref.child.jar', 'child.jar')
    job('turbine', *args, hits=1, misses=0)
    parity('ref.child.jar', 'child.jar')


def sources():
    # Put R in the first compilation unit so even the one-file edit emits both
    # R classes. A similarly named class must *not* be filtered from D8.
    for i in range(20):
        src = f'''package app;
public class View{i} extends Sibling {{
    public String name(android.view.View view) {{ return REV + view.getId() + R.id.button; }}
}}'''
        if i == 0:
            src += '''
class R { static class id { static int button = 42; } }
class Reader {}'''
        (cwd / f'View{i}.java').write_text(src)


def fused(label, count, *, clean=False, misses=0):
    cp = ['deps.jar', 'android.jar']
    inputs = [f'View{i}.java' for i in range(count)]
    opts = ['--exclude-r', '--async-javac-jar']
    extra_cp = []
    if clean:
        inputs.append('Sibling.java')
    else:
        cp.insert(0, 'siblings.jar')
        opts += ['--compliment-jar', 'siblings.jar']
        extra_cp = ['--classpath', 'siblings.jar']
    compile_args = ['-proc:none', '-cp', ':'.join(cp), '--release', '17', *inputs]
    ref = f'{label}.ref'
    # Time just the two stock CLI processes, excluding reference ZIP assembly.
    elapsed = stock(*javac, '-d', ref, *compile_args)
    stock(*java, '-cp', '..', 'Pack', ref, ref + '.javac.jar')
    resources = {'app/R.class', 'app/R$id.class'}
    with zipfile.ZipFile(cwd / (ref + '.javac.jar')) as classes, \
         zipfile.ZipFile(cwd / 'r.jar', 'w') as r, zipfile.ZipFile(cwd / 'program.jar', 'w') as program:
        assert resources < set(classes.namelist())
        for name in classes.namelist():
            (r if name in resources else program).writestr(name, classes.read(name))
    elapsed += stock(*d8, *dex_opts, *extra_cp, '--classpath', 'r.jar', '--output', ref + '.dex.jar', 'program.jar')

    def run_once(**checks):
        for suffix in ('.javac.jar', '.dex.jar'):
            (cwd / (label + suffix)).unlink(missing_ok=True)
        latency = job('fuse-javac-d8', '--javac-out', label + '.javac.jar', *opts,
                      '--javac', *compile_args, '--d8', *dex_opts, '--output', label + '.dex.jar', **checks)
        for suffix in ('.javac.jar', '.dex.jar'):
            parity(ref + suffix, label + suffix)
        return latency

    run_once(hits=2, misses=misses)
    hot = statistics.median(run_once(hits=len(cp), misses=0) for _ in range(3))
    speedup = elapsed / hot
    print(f'{label}: SHA-256 javac+dex OK, stock {elapsed*1000:.1f} ms, fused {hot*1000:.1f} ms, {speedup:.1f}x')
    if not clean:
        assert speedup >= 2, (label, speedup)


def invalidate():
    # Atomic replacement with unchanged mtime and size. The new constant must
    # reach both fused outputs, not just cause a cache miss.
    old, new = cwd / 'deps.jar', cwd / 'new.jar'
    stamp = old.stat()
    with zipfile.ZipFile(old) as src, zipfile.ZipFile(new, 'w') as dst:
        dst.writestr('lib/Dep.class', src.read('lib/Dep.class').replace(b'REV1', b'REV2'))
    os.utime(new, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
    new.replace(old)
    assert old.stat().st_size == stamp.st_size and old.stat().st_ino != stamp.st_ino
    fused('replaced', 1, misses=1)
    for suffix in ('.javac.jar', '.dex.jar'):
        assert (cwd / ('one' + suffix)).read_bytes() != (cwd / ('replaced' + suffix)).read_bytes()


subprocess.run([nos, 'checkpoint', 'im', '--wait-stdin', 'ready', '--', *worker], check=True, timeout=60)
pool = subprocess.Popen([nos, 'pool', 'start', 'im', '-W', '1', '--idle-timeout', '120'])
try:
    deadline = time.monotonic() + 10
    while subprocess.run([nos, 'pool', '--status', 'im'], capture_output=True, timeout=5).returncode:
        assert pool.poll() is None and time.monotonic() < deadline, 'pool failed to start'
        time.sleep(.02)
    single_tools()
    sources()
    fused('one', 1, misses=1)  # first use of siblings.jar
    fused('ten', 10)
    fused('clean', 20, clean=True)
    # Synchronous, no --exclude-r: both R definitions become program classes.
    job('fuse-javac-d8', '--javac-out', 'nested/all.jar', '--javac', '-proc:none', '--release', '17',
        '-cp', 'siblings.jar:deps.jar:android.jar', 'View0.java', '--d8', *dex_opts,
        '--classpath', 'siblings.jar', '--output', 'all.dex.jar', hits=6, misses=0)
    parity('one.ref.javac.jar', 'nested/all.jar')
    with zipfile.ZipFile(cwd / 'all.dex.jar') as dex:
        assert {'app/R.dex', 'app/R$id.dex', 'app/Reader.dex'} <= set(dex.namelist())
    # A failed async write must be reported before the reply, not swallowed.
    (cwd / 'out').rename(cwd / 'blocked.jar')  # non-empty directory
    job('fuse-javac-d8', '--javac-out', 'blocked.jar', '--async-javac-jar', '--javac',
        '-proc:none', '-cp', 'deps.jar', '--release', '17', 'Sibling.java',
        '--d8', *dex_opts, '--output', 'bad.dex.jar', error=True)
    invalidate()
finally:
    try:
        subprocess.run([nos, 'pool', '--shutdown', 'im'], timeout=15, check=False)
        assert pool.wait(timeout=15) == 0
    except subprocess.TimeoutExpired:
        pool.kill()
        pool.wait()
        raise
assert not Path(f'/proc/{worker_pid}').exists(), worker_pid
print('PASS: one worker, javac/D8/Turbine/fusion parity, shared cache, invalidation, no idle JAR FDs')
PY
