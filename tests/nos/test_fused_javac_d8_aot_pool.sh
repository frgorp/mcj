#!/usr/bin/env bash
# Exercise a single resident zero-JVM fused javac + D8 native worker over
# mcj-nos pool --exec on Linux. Set JDK23 (or JAVA_HOME) and D8_JAR; optionally
# set ANDROID_JAR (auto-detected beside D8_JAR or under ANDROID_HOME/ANDROID_SDK_ROOT),
# FUSED_WORKER_BIN (prebuilt native worker), MCJ, NOS, MCJ_CACHE_DIR, MCJ_RUNTIME_DIR.
set -euo pipefail
umask 077
root=$(cd "$(dirname "$0")/../.." && pwd)
unset _JAVA_OPTIONS JAVA_TOOL_OPTIONS JDK_JAVA_OPTIONS JDK_JAVAC_OPTIONS CLASSPATH

jdk=
for candidate in "${JDK23:-}" "${JDK_HOME:-}" "${JAVA_HOME:-}" /usr/lib/jvm/java-23-openjdk-*; do
    [[ -n "$candidate" && -f "$candidate/jmods/jdk.compiler.jmod" && -x "$candidate/bin/javac" ]] || continue
    if [[ $("$candidate/bin/javac" -version 2>&1) =~ ^javac\ 23([.+-]|$) ]]; then
        jdk=$(realpath "$candidate")
        break
    fi
done
if [[ -z $jdk ]]; then
    echo 'SKIP: fused javac+D8 AOT pool requires JDK 23 with jmods/jdk.compiler.jmod (set JDK23)'
    exit 0
fi

d8=${D8_JAR:-}
if [[ -z $d8 || ! -f $d8 ]]; then
    echo 'SKIP: fused javac+D8 AOT pool requires D8_JAR'
    exit 0
fi
d8=$(realpath "$d8")

android=${ANDROID_JAR:-}
if [[ -z $android ]]; then
    sdk_root=$(dirname "$(dirname "$(dirname "$(dirname "$d8")")")")
    for base in "${ANDROID_HOME:-}" "${ANDROID_SDK_ROOT:-}" "$sdk_root"; do
        [[ -n $base && -d "$base/platforms" ]] || continue
        while IFS= read -r p; do
            if [[ -n $p && -f $p ]]; then
                android=$p
                break 2
            fi
        done < <(printf '%s\n' "$base"/platforms/android-*/android.jar | sort -V -r)
    done
fi
if [[ -z $android || ! -f $android ]]; then
    echo 'SKIP: fused javac+D8 AOT pool requires ANDROID_JAR (or ANDROID_HOME with android.jar)'
    exit 0
fi
android=$(realpath "$android")

t=$(mktemp -d "${TMPDIR:-/tmp}/fused-aot.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export JAVA_HOME="$jdk" TZ=UTC MCJ_CACHE_DIR="${MCJ_CACHE_DIR:-$t/cache}"
export MCJ_RUNTIME_DIR="${MCJ_RUNTIME_DIR:-$root/src/native/runtime}"
nos=$(realpath "${NOS:-$root/build/mcj-nos}")
worker=${FUSED_WORKER_BIN:-}
if [[ -z $worker ]]; then
    nice -n19 "$jdk/bin/javac" --release 17 -Xlint:all -Werror -cp "$d8" -d "$t/worker" \
        "$root/runner/McjNosToolWorker.java" "$root/runner/McjNosD8Bridge.java"
    "$jdk/bin/jar" cf "$t/worker.jar" -C "$t/worker" .
    worker="$t/fused_worker"
    nice -n19 "${MCJ:-$root/build/mcj}" aot --jdk-home "$jdk" --no-android --no-bake-plugins \
        --release-version 23 --gc=stw -O1 -j4 --main McjNosToolWorker \
        --keep McjNosD8Bridge \
        --keep com.sun.tools.javac.resources.compiler \
        --keep com.sun.tools.javac.resources.javac \
        --keep com.sun.tools.javac.resources.launcher \
        --keep com.sun.tools.javac.resources.ct \
        --keep com.sun.tools.javac.resources.version \
        --keep com.sun.tools.javac.platform.JDKPlatformProvider \
        "$t/worker.jar" "$d8" -o "$worker"
fi
worker=$(realpath "$worker")
cd "$t"
mkdir state 'job dir'
cp "$root"/tests/fixtures/{CoreTest,OopAndLambdaTest}.java 'job dir/'

# Reference STORED JAR packer matching McjNosD8Bridge.writeJar.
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
                entry.setTime(315532800000L); // 1980-01-01 UTC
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
nice -n19 "$jdk/bin/javac" --release 17 Pack.java

nice -n19 python3 -I - "$nos" "$worker" "$jdk" "$d8" "$android" <<'PY'
import ctypes, hashlib, os, re, subprocess, sys, time, zipfile
from pathlib import Path

assert ctypes.CDLL(None).prctl(36, 1, 0, 0, 0) == 0  # PR_SET_CHILD_SUBREAPER
nos, worker, jdk, d8_jar, android = sys.argv[1:]
root = Path.cwd()
cwd = root / 'job dir'
(cwd / 'android.jar').symlink_to(android)
java = [jdk + '/bin/java', '-XX:-UsePerfData']
javac = [jdk + '/bin/javac', '-J-XX:-UsePerfData']
d8 = [*java, '-cp', d8_jar, 'com.android.tools.r8.D8']

(cwd / 'Dep.java').write_text('package lib; public class Dep { public static final String REV = "revA"; }\n')
subprocess.run([*javac, '--release', '17', '-proc:none', '-d', 'dep', 'Dep.java'], cwd=cwd, check=True)
dep_bytes = (cwd / 'dep/lib/Dep.class').read_bytes()


def write_dep(path, rev):
    with zipfile.ZipFile(cwd / path, 'w') as z:
        z.writestr('lib/Dep.class', dep_bytes.replace(b'revA', rev))


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def pack(cls_dir, jar_path):
    subprocess.run([*java, '-cp', str(root), 'Pack', str(cls_dir), str(jar_path)], check=True)


def stock_javac_d8(label, javac_args, d8_args, *, exclude_r=False):
    ref_cls = cwd / f'{label}.ref_cls'
    ref_dex = cwd / f'{label}.ref_dex'
    ref_jar = cwd / f'{label}.ref.javac.jar'
    subprocess.run([*javac, '-d', ref_cls, *javac_args], cwd=cwd, check=True)
    pack(ref_cls, ref_jar)
    d8_in = ref_jar
    extra = []
    if exclude_r:
        r_jar = cwd / f'{label}.r.jar'
        p_jar = cwd / f'{label}.prog.jar'
        with zipfile.ZipFile(ref_jar) as src, zipfile.ZipFile(r_jar, 'w') as r, zipfile.ZipFile(p_jar, 'w') as p:
            for name in src.namelist():
                base = name.rsplit('/', 1)[-1]
                (r if base == 'R.class' or (base.startswith('R$') and base.endswith('.class')) else p).writestr(
                    name, src.read(name))
        extra = ['--classpath', str(r_jar)]
        d8_in = p_jar
    ref_dex.mkdir()
    subprocess.run([*d8, *extra, *d8_args, '--output', ref_dex, d8_in], cwd=cwd, check=True)
    return sha(ref_jar), sha(ref_dex / 'classes.dex')


def pool(action, *args):
    return subprocess.run([nos, 'pool', action, 'state', *args], capture_output=True, timeout=60)


pid, jmods, stats, samples = None, None, (0, 0), []


def check_idle():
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
    if jmods is None:
        jmods = modules
    assert modules == jmods, (modules ^ jmods)
    status = (proc / 'status').read_text()
    return tuple(int(re.search(rf'^{field}:\s+(\d+) kB', status, re.M)[1])
                 for field in ('VmRSS', 'VmHWM'))


def run_job(tool, *args, error=False):
    global stats
    r = pool('run', '--cwd', cwd, '--', '--tool', tool, *args)
    assert not r.stdout, r
    trailer = re.search(rb'(?m)^CACHE hits=(\d+) misses=(\d+) evictions=(\d+) bytes=(\d+)\n\Z', r.stderr)
    assert trailer, r
    diag = r.stderr[:trailer.start()]
    hits, misses, evicted, size = map(int, trailer.groups())
    assert evicted == 0 and size <= 128 << 20, trailer.groups()
    delta = (hits - stats[0], misses - stats[1])
    stats = (hits, misses)
    assert (r.returncode != 0) == error, (tool, args, r.returncode, diag)
    samples.append(check_idle())
    return r.returncode, diag, delta


cmd = [nos, 'pool', 'start', 'state', '-W', '1', '--exec', worker]
for arg in ('--mcj-gc-arena=256M', '--aot', '--warm-jdk', '--cache-jars', '--cache-max-mb', '128', '--cache-stats'):
    cmd.extend(['--exec-arg', arg])
server = subprocess.Popen(cmd, start_new_session=True)
try:
    deadline = time.monotonic() + 20
    while pool('--status').returncode != 0:
        assert server.poll() is None and time.monotonic() < deadline, 'pool failed to start'
        time.sleep(0.05)

    write_dep('deps.jar', b'revA')
    (cwd / 'Use.java').write_text(
        'package app;\n'
        'public class Use { public String id() { return lib.Dep.REV + R.id.btn + new Reader().toString(); } }\n'
        'class R { static class id { static int btn = 7; } }\n'
        'class Reader {}\n'
    )
    (cwd / 'Sibling.java').write_text('package app; public class Sibling extends lib.Dep {}\n')
    sib_cls = cwd / 'sib_cls'
    subprocess.run([*javac, '--release', '17', '-proc:none', '-cp', 'deps.jar', '-d', sib_cls, 'Sibling.java'],
                   cwd=cwd, check=True)
    pack(sib_cls, cwd / 'siblings.jar')

    # 1. Pure in-RAM fused CoreTest + OopAndLambdaTest (no --javac-out, zero .class/.jar disk writes).
    _, fix_dex = stock_javac_d8(
        'fix',
        ['--release', '17', '-proc:none', 'CoreTest.java', 'OopAndLambdaTest.java'],
        ['--lib', 'android.jar', '--min-api', '26'],
    )
    before_files = {p.relative_to(cwd) for p in cwd.rglob('*') if p.suffix in ('.class', '.jar')}
    (cwd / 'fix_ram').mkdir()
    _, diag, delta = run_job(
        'fuse-javac-d8',
        '--javac', '--release', '17', '-proc:none', 'CoreTest.java', 'OopAndLambdaTest.java',
        '--d8', '--lib', 'android.jar', '--min-api', '26', '--output', 'fix_ram',
    )
    assert diag == b'' and delta == (0, 1), (diag, delta)  # cold android.jar
    assert sha(cwd / 'fix_ram/classes.dex') == fix_dex
    after_files = {p.relative_to(cwd) for p in cwd.rglob('*') if p.suffix in ('.class', '.jar')}
    assert after_files == before_files, ('unexpected intermediate outputs', after_files - before_files)
    print('OK: pure in-RAM fused CoreTest+OopAndLambdaTest (bit-exact .dex, 0 intermediate .class/.jar)')

    # 2. Standalone --tool javac and --tool d8 subcommands reuse the same warm cache.
    (cwd / 'single_cls').mkdir()
    _, diag, delta = run_job('javac', '--release', '17', '-proc:none', '-cp', 'deps.jar', '-d', 'single_cls', 'Sibling.java')
    assert diag == b'' and delta == (0, 1), (diag, delta)  # cold deps.jar
    assert sha(cwd / 'single_cls/app/Sibling.class') == sha(sib_cls / 'app/Sibling.class')
    (cwd / 'single_dex').mkdir()
    _, diag, delta = run_job('d8', '--lib', 'android.jar', '--min-api', '26', '--output', 'single_dex', 'fix.ref.javac.jar')
    assert diag == b'' and delta == (1, 0), (diag, delta)  # warm android.jar hit
    assert sha(cwd / 'single_dex/classes.dex') == fix_dex
    print('OK: standalone --tool javac and --tool d8 share warm cache')

    # 3. Fused with cached -cp, --exclude-r, --compliment-jar, --javac-out (sync + async).
    use_jc = ['--release', '17', '-proc:none', '-cp', 'deps.jar:siblings.jar', 'Use.java']
    use_jar_sha, use_dex_sha = stock_javac_d8(
        'use', use_jc,
        ['--lib', 'android.jar', '--classpath', 'deps.jar', '--classpath', 'siblings.jar', '--min-api', '26'],
        exclude_r=True,
    )
    for mode, extra in (('ram', []), ('sync', ['--javac-out', 'use_sync.javac.jar']),
                        ('async', ['--javac-out', 'use_async.javac.jar', '--async-javac-jar'])):
        out_dir = cwd / f'use_{mode}'
        out_dir.mkdir()
        _, diag, delta = run_job(
            'fuse-javac-d8', '--exclude-r', '--compliment-jar', 'siblings.jar', *extra,
            '--javac', *use_jc,
            '--d8', '--lib', 'android.jar', '--classpath', 'deps.jar', '--min-api', '26', '--output', out_dir,
        )
        assert diag == b'', diag
        assert sha(out_dir / 'classes.dex') == use_dex_sha
        if mode != 'ram':
            assert sha(cwd / f'use_{mode}.javac.jar') == use_jar_sha
    # Also verify --exclude-r actually strips R/R$id while retaining Reader.
    (cwd / 'use_fp').mkdir()
    fp_jar = cwd / 'use_fp.dex.jar'
    run_job(
        'fuse-javac-d8', '--exclude-r', '--compliment-jar', 'siblings.jar',
        '--javac', *use_jc,
        '--d8', '--lib', 'android.jar', '--classpath', 'deps.jar', '--intermediate',
        '--file-per-class-file', '--min-api', '26', '--output', fp_jar,
    )
    with zipfile.ZipFile(fp_jar) as z:
        names = set(z.namelist())
        assert 'app/Use.dex' in names and 'app/Reader.dex' in names, names
        assert 'app/R.dex' not in names and 'app/R$id.dex' not in names, names
    # --async-javac-jar without --javac-out must be rejected.
    _, diag, _ = run_job(
        'fuse-javac-d8', '--async-javac-jar',
        '--javac', '--release', '17', '-proc:none', 'CoreTest.java',
        '--d8', '--lib', 'android.jar', '--min-api', '26', '--output', 'use_ram',
        error=True,
    )
    assert b'--async-javac-jar requires --javac-out' in diag, diag
    print('OK: --javac-out (sync/async bit-exact JAR), --exclude-r, --compliment-jar, invalid flag')

    # 4. Compile error returns non-zero + exact stderr without writing partial .dex/.jar; worker stays healthy.
    bad = cwd / 'Bad.java'
    bad.write_text('package app; public class Bad { int x = ; }\n')
    ref_bad = subprocess.run([*javac, '--release', '17', '-proc:none', '-d', 'bad_ref', str(bad)],
                             cwd=cwd, capture_output=True)
    assert ref_bad.returncode != 0 and b'error:' in ref_bad.stderr
    bad_dex = cwd / 'bad_dex'
    bad_dex.mkdir()
    bad_jar = cwd / 'bad.javac.jar'
    rc, diag, _ = run_job(
        'fuse-javac-d8', '--javac-out', bad_jar,
        '--javac', '--release', '17', '-proc:none', str(bad),
        '--d8', '--lib', 'android.jar', '--min-api', '26', '--output', bad_dex,
        error=True,
    )
    assert rc == ref_bad.returncode and diag == ref_bad.stderr, (rc, ref_bad.returncode, diag, ref_bad.stderr)
    assert not any(bad_dex.iterdir()) and not bad_jar.exists()
    print('OK: compile error exact stderr, no partial .dex/.jar, worker stays alive')

    # 5. Incremental edit + same-size/same-mtime atomic deps.jar invalidation.
    (cwd / 'Use.java').write_text(
        'package app;\n'
        'public class Use { public String id() { return lib.Dep.REV + ":edited"; } }\n'
    )
    old = cwd / 'deps.jar'
    st = old.stat()
    write_dep('deps.new.jar', b'revB')
    os.utime(cwd / 'deps.new.jar', ns=(st.st_atime_ns, st.st_mtime_ns))
    (cwd / 'deps.new.jar').replace(old)
    assert old.stat().st_size == st.st_size and old.stat().st_ino != st.st_ino
    _, edit_dex_sha = stock_javac_d8(
        'edit', ['--release', '17', '-proc:none', '-cp', 'deps.jar', 'Use.java'],
        ['--lib', 'android.jar', '--classpath', 'deps.jar', '--min-api', '26'],
    )
    assert edit_dex_sha != use_dex_sha
    (cwd / 'edit_dex').mkdir()
    _, diag, delta = run_job(
        'fuse-javac-d8',
        '--javac', '--release', '17', '-proc:none', '-cp', 'deps.jar', 'Use.java',
        '--d8', '--lib', 'android.jar', '--classpath', 'deps.jar', '--min-api', '26', '--output', 'edit_dex',
    )
    assert diag == b'' and delta == (2, 1), (diag, delta)  # 1 miss for deps.jar (javac), 2 hits (d8 deps + android)
    assert sha(cwd / 'edit_dex/classes.dex') == edit_dex_sha
    print('OK: incremental edit + same-size/same-mtime deps.jar invalidation')

    # 6. Repeated 12-job soak checking RSS/HWM stability & constant FD set.
    replay_dir = cwd / 'replay'
    replay_dir.mkdir()
    replay_samples = []
    for i in range(12):
        (replay_dir / 'classes.dex').unlink(missing_ok=True)
        run_job(
            'fuse-javac-d8',
            '--javac', '--release', '17', '-proc:none', 'CoreTest.java', 'OopAndLambdaTest.java',
            '--d8', '--lib', 'android.jar', '--min-api', '26', '--output', replay_dir,
        )
        assert sha(replay_dir / 'classes.dex') == fix_dex
        replay_samples.append(samples[-1])
    for label, series in zip(('VmRSS', 'VmHWM'), zip(*replay_samples)):
        print(f'{label} (KiB) over 12 jobs: first={series[0]} last={series[-1]} peak={max(series)}')
        assert max(series[6:]) <= max(series[:6]) + 64 * 1024, (label, series)
    print(f'jmod FDs (constant, unique): {len(jmods)}')
finally:
    try:
        pool('--shutdown').check_returncode()
        assert server.wait(timeout=15) == 0
    finally:
        if server.poll() is None:
            os.killpg(server.pid, 9)
            server.wait()
assert pool('--status').returncode != 0 and not Path(f'/proc/{pid}').exists(), pid
assert not Path('/proc/thread-self/children').read_text().strip(), 'leaked child process'
print('PASS: resident zero-JVM fused javac+D8 AOT pool parity, FDs, RSS and shutdown')
PY
