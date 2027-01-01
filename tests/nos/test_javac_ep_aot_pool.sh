#!/usr/bin/env bash
# Exercise a resident sealed AOT javac + Error Prone + NullAway worker
# (optionally with an extra Error Prone plugin JAR) over mcj-nos pool --exec.
#
# Skips cleanly (exit 0) when JDK 23 (with jmods/jdk.compiler.jmod), EP_JAR,
# or NULLAWAY_JAR is absent. Override paths via env vars:
#   JDK23, JDK_HOME, JAVA_HOME, EP_JAR, NULLAWAY_JAR, EP_PLUGIN_JAR (optional),
#   JAVAC_EP_WORKER_BIN (optional prebuilt binary), MCJ, NOS, MCJ_JOBS, MCJ_CACHE_DIR.
set -euo pipefail
umask 077

root=$(cd "$(dirname "$0")/../.." && pwd)
unset _JAVA_OPTIONS JAVA_TOOL_OPTIONS JDK_JAVA_OPTIONS JDK_JAVAC_OPTIONS CLASSPATH

jdk=""
major=""
for candidate in "${JDK23:-}" "${JDK_HOME:-}" "${JAVA_HOME:-}" \
                 /usr/lib/jvm/java-23-openjdk-* \
                 /usr/lib/jvm/java-24-openjdk-* \
                 /usr/lib/jvm/java-25-openjdk-*; do
    [[ -f "$candidate/jmods/jdk.compiler.jmod" && -x "$candidate/bin/javac" ]] || continue
    ver=$("$candidate/bin/javac" -version 2>&1 || true)
    m=$(printf '%s\n' "$ver" | sed -nE 's/^javac ([0-9]+).*/\1/p' | head -n1)
    if [[ -n "$m" && "$m" -ge 23 ]]; then
        jdk=$(realpath "$candidate")
        major="$m"
        break
    fi
done

if [[ -z "$jdk" ]]; then
    echo 'SKIP: javac EP AOT pool requires JDK 23+ with jmods/jdk.compiler.jmod (set JDK23)'
    exit 0
fi

ep_jar="${EP_JAR:-}"
na_jar="${NULLAWAY_JAR:-}"
if [[ -z "$ep_jar" || ! -f "$ep_jar" ]]; then
    echo 'SKIP: javac EP AOT pool requires EP_JAR pointing to error_prone_core.jar'
    exit 0
fi
if [[ -z "$na_jar" || ! -f "$na_jar" ]]; then
    echo 'SKIP: javac EP AOT pool requires NULLAWAY_JAR pointing to nullaway.jar'
    exit 0
fi

plugin_jars=("$(realpath "$ep_jar")" "$(realpath "$na_jar")")
if [[ -n "${EP_PLUGIN_JAR:-}" && -f "${EP_PLUGIN_JAR}" ]]; then
    plugin_jars+=("$(realpath "${EP_PLUGIN_JAR}")")
fi

t=$(mktemp -d "${TMPDIR:-/tmp}/javac-ep-aot.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export JAVA_HOME="$jdk" MCJ_CACHE_DIR="${MCJ_CACHE_DIR:-$t/cache}"
export MCJ_RUNTIME_DIR="${MCJ_RUNTIME_DIR:-$root/src/native/runtime}"
nos=$(realpath "${NOS:-$root/build/mcj-nos}")
worker="${JAVAC_EP_WORKER_BIN:-}"

if [[ -z "$worker" ]]; then
    nice -n19 "$jdk/bin/javac" --release 17 -Xlint:all -Werror -d "$t/worker" \
        "$root/runner/McjNosToolWorker.java"
    "$jdk/bin/jar" cf "$t/worker.jar" -C "$t/worker" .
    seal_flags=()
    for pj in "${plugin_jars[@]}"; do
        seal_flags+=(--seal-plugins "$pj")
    done
    worker="$t/javac_ep_worker"
    nice -n19 "${MCJ:-$root/build/mcj}" aot --jdk-home "$jdk" --no-android \
        --release-version "$major" --gc=stw -O1 -j"${MCJ_JOBS:-4}" --main McjNosToolWorker \
        --keep com.sun.tools.javac.resources.compiler \
        --keep com.sun.tools.javac.resources.javac \
        --keep com.sun.tools.javac.resources.launcher \
        --keep com.sun.tools.javac.resources.ct \
        --keep com.sun.tools.javac.resources.version \
        --keep com.sun.tools.javac.platform.JDKPlatformProvider \
        --keep com.sun.tools.javac.api.JavacTrees \
        --keep com.sun.tools.javac.parser.UnicodeReader \
        --keep com.github.benmanes.caffeine.cache.PS \
        --keep com.github.benmanes.caffeine.cache.PSMS \
        --keep com.github.benmanes.caffeine.cache.SS \
        --keep com.github.benmanes.caffeine.cache.SSMS \
        --keep com.github.benmanes.caffeine.cache.FS \
        --keep com.github.benmanes.caffeine.cache.FSMS \
        --keep com.github.benmanes.caffeine.cache.WS \
        --keep com.github.benmanes.caffeine.cache.WSMS \
        "${seal_flags[@]}" \
        "$t/worker.jar" -o "$worker"
fi
worker=$(realpath "$worker")
pp=$(IFS=:; echo "${plugin_jars[*]}")

mkdir -p "$t"/{state,ann/org/jspecify/annotations,ann_cls,src,unsealed_src,unsealed_cls/META-INF/services}

cat >"$t/ann/org/jspecify/annotations/NullMarked.java" <<'JAVA'
package org.jspecify.annotations;
import java.lang.annotation.*;
@Documented
@Target({ElementType.MODULE, ElementType.PACKAGE, ElementType.TYPE, ElementType.METHOD, ElementType.CONSTRUCTOR})
@Retention(RetentionPolicy.CLASS)
public @interface NullMarked {}
JAVA
"$jdk/bin/javac" --release 17 -d "$t/ann_cls" "$t/ann/org/jspecify/annotations/NullMarked.java"
"$jdk/bin/jar" cf "$t/ann.jar" -C "$t/ann_cls" .

cat >"$t/src/Clean.java" <<'JAVA'
package smoke;
import org.jspecify.annotations.NullMarked;
@NullMarked
public class Clean {
    public static String greet(String name) {
        return "hi " + name;
    }
}
JAVA

cat >"$t/src/Buggy.java" <<'JAVA'
package smoke;
import org.jspecify.annotations.NullMarked;
@NullMarked
public class Buggy {
    public static boolean self(String s) {
        return s.equals(s);
    }
    public static String badNull() {
        return null;
    }
}
JAVA

cat >"$t/src/Plain.java" <<'JAVA'
public class Plain {
    public static int add(int a, int b) { return a + b; }
}
JAVA

cat >"$t/unsealed_src/UnsealedPlugin.java" <<'JAVA'
import com.sun.source.util.JavacTask;
import com.sun.source.util.Plugin;
public class UnsealedPlugin implements Plugin {
    public String getName() { return "UnsealedPlugin"; }
    public void init(JavacTask task, String... args) {}
}
JAVA
"$jdk/bin/javac" --release 17 -d "$t/unsealed_cls" "$t/unsealed_src/UnsealedPlugin.java"
printf 'UnsealedPlugin\n' >"$t/unsealed_cls/META-INF/services/com.sun.source.util.Plugin"
"$jdk/bin/jar" cf "$t/unsealed.jar" -C "$t/unsealed_cls" .

cd "$t"
nice -n19 python3 -I - "$nos" "$worker" "$jdk/bin/javac" "$pp" "${#plugin_jars[@]}" <<'PY'
import hashlib, os, re, subprocess, sys, time
from pathlib import Path

nos, worker, javac, pp, n_jars = sys.argv[1:]
cwd = Path.cwd()

ep_flags = [
    '-J--add-exports=jdk.compiler/com.sun.tools.javac.api=ALL-UNNAMED',
    '-J--add-exports=jdk.compiler/com.sun.tools.javac.file=ALL-UNNAMED',
    '-J--add-exports=jdk.compiler/com.sun.tools.javac.main=ALL-UNNAMED',
    '-J--add-exports=jdk.compiler/com.sun.tools.javac.model=ALL-UNNAMED',
    '-J--add-exports=jdk.compiler/com.sun.tools.javac.parser=ALL-UNNAMED',
    '-J--add-exports=jdk.compiler/com.sun.tools.javac.processing=ALL-UNNAMED',
    '-J--add-exports=jdk.compiler/com.sun.tools.javac.tree=ALL-UNNAMED',
    '-J--add-exports=jdk.compiler/com.sun.tools.javac.util=ALL-UNNAMED',
    '-J--add-opens=jdk.compiler/com.sun.tools.javac.code=ALL-UNNAMED',
    '-J--add-opens=jdk.compiler/com.sun.tools.javac.comp=ALL-UNNAMED',
    '-XDcompilePolicy=simple',
    '--should-stop=ifError=FLOW',
    '-cp', 'ann.jar',
    '-processorpath', pp,
    '-Xplugin:ErrorProne -XepOpt:NullAway:OnlyNullMarked -Xep:NullAway:ERROR',
]


def hashes(out):
    if not out.exists():
        return {}
    return {str(p.relative_to(out)): hashlib.sha256(p.read_bytes()).hexdigest()
            for p in out.rglob('*.class')}


def pool(action, *args):
    return subprocess.run([nos, 'pool', action, 'state', *args], capture_output=True, timeout=60)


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
    if jmods is None:
        jmods = modules
    assert modules == jmods, (modules ^ jmods)
    status = (proc / 'status').read_text()
    return tuple(int(re.search(rf'^{field}:\s+(\d+) kB', status, re.M)[1])
                 for field in ('VmRSS', 'VmHWM'))


def strip_trailer(stderr, expected_delta):
    global stats
    trailer = re.search(rb'(?m)^CACHE hits=(\d+) misses=(\d+) evictions=(\d+) bytes=(\d+)\n\Z', stderr)
    assert trailer, stderr
    diag = stderr[:trailer.start()]
    hits, misses, evicted, size = map(int, trailer.groups())
    if expected_delta is not None:
        assert (hits - stats[0], misses - stats[1]) == expected_delta, (stats, trailer.groups(), expected_delta)
    assert evicted == 0, trailer.groups()
    stats = hits, misses
    return diag


def run_job(args, expected_delta):
    global jobs
    jobs += 1
    out = Path(f'out{jobs}')
    res = pool('run', '--cwd', cwd, '--', '-d', out, *args)
    diag = strip_trailer(res.stderr, expected_delta)
    samples.append(idle())
    return res.returncode, res.stdout, diag, hashes(out), out


def jdk_ref(args, name):
    ref = Path(f'ref_{name}')
    r = subprocess.run([javac, '-d', ref, *args], capture_output=True, timeout=60)
    return r.returncode, r.stdout, r.stderr, hashes(ref)


cmd = [
    nos, 'pool', 'start', 'state', '-W', '1', '--exec', worker,
    '--exec-arg', '--mcj-gc-arena=256M',
    '--exec-arg', '--aot',
    '--exec-arg', '--warm-jdk',
    '--exec-arg', '--cache-jars',
    '--exec-arg', '--cache-max-mb', '--exec-arg', '64',
    '--exec-arg', '--cache-stats',
]
pid, jmods, stats, samples, jobs = None, None, (0, 0), [], 0
server = subprocess.Popen(cmd, start_new_session=True)
try:
    deadline = time.monotonic() + 30
    while pool('--status').returncode:
        assert server.poll() is None and time.monotonic() < deadline, 'pool failed to start'
        time.sleep(0.05)

    # 1. Clean.java: miss on first run, hit on second run, bit-exact SHA-256
    clean_args = ep_flags + [cwd / 'src/Clean.java']
    ref_clean = jdk_ref(clean_args, 'clean')
    assert ref_clean[0] == 0 and not ref_clean[1] and not ref_clean[2] and ref_clean[3], ref_clean
    rc, out_b, err_b, h, _ = run_job(clean_args, (0, 1))
    assert (rc, out_b, err_b, h) == ref_clean, ('clean #1 mismatch', ref_clean, (rc, out_b, err_b, h))
    rc, out_b, err_b, h, _ = run_job(clean_args, (1, 0))
    assert (rc, out_b, err_b, h) == ref_clean, ('clean #2 cache-hit mismatch', ref_clean, (rc, out_b, err_b, h))
    print(f'PASS: Clean.java bit-exact SHA-256 + cached -cp hit ({n_jars} sealed plugin JARs)')

    # 2. Buggy.java: matching exit 1 + byte-for-byte diagnostics ([SelfEquals] + [NullAway])
    bug_args = ep_flags + [cwd / 'src/Buggy.java']
    ref_bug = jdk_ref(bug_args, 'bug')
    assert ref_bug[0] == 1 and b'[SelfEquals]' in ref_bug[2] and b'[NullAway]' in ref_bug[2], ref_bug
    rc, out_b, err_b, h, _ = run_job(bug_args, (1, 0))
    assert (rc, out_b, err_b, h) == ref_bug, ('buggy mismatch', ref_bug, (rc, out_b, err_b, h))
    print('PASS: Buggy.java exit code 1 + byte-for-byte [SelfEquals]/[NullAway] diagnostics')

    # 3. Omitted -processorpath (default CWD URL must not be falsely rejected)
    plain_args = [cwd / 'src/Plain.java']
    ref_plain = jdk_ref(plain_args, 'plain')
    assert ref_plain[0] == 0 and ref_plain[3], ref_plain
    rc, out_b, err_b, h, _ = run_job(plain_args, (0, 0))
    assert (rc, out_b, err_b, h) == ref_plain, ('plain omitted -processorpath mismatch', ref_plain, (rc, out_b, err_b, h))
    print('PASS: omitted -processorpath default CWD accepted')

    # 4. Uncached -cp JAR fallback (via -implicit:none)
    uncached_args = ep_flags + ['-implicit:none', cwd / 'src/Clean.java']
    rc, out_b, err_b, h, _ = run_job(uncached_args, (0, 0))
    assert (rc, out_b, err_b, h) == ref_clean, ('uncached -cp mismatch', ref_clean, (rc, out_b, err_b, h))
    print('PASS: uncached -cp JAR fallback with sealed plugin')

    # 5. Unsealed plugin JAR refused + worker PID stays healthy
    before_pid = pid
    uns_args = ['-cp', 'ann.jar', '-processorpath', 'unsealed.jar', '-Xplugin:UnsealedPlugin', cwd / 'src/Clean.java']
    rc, out_b, err_b, _, _ = run_job(uns_args, (1, 0))
    assert rc != 0, ('unsealed plugin JAR unexpectedly succeeded', rc, out_b, err_b)
    assert re.search(rb'seal-plugins|unsealed', err_b, re.I), err_b
    assert pid == before_pid, ('worker restarted on unsealed JAR', before_pid, pid)
    rc, out_b, err_b, h, _ = run_job(clean_args, (1, 0))
    assert (rc, out_b, err_b, h) == ref_clean, 'worker unhealthy after unsealed JAR refusal'
    print(f'PASS: unsealed plugin JAR refused (rc!=0), worker stayed alive (pid={pid})')

    # 6. Unsealed plugin directory (containing META-INF/services) refused + worker alive
    dir_args = ['-cp', 'ann.jar', '-processorpath', 'unsealed_cls', '-Xplugin:UnsealedPlugin', cwd / 'src/Clean.java']
    rc, out_b, err_b, _, _ = run_job(dir_args, (1, 0))
    assert rc != 0, ('unsealed plugin dir unexpectedly succeeded', rc, out_b, err_b)
    assert re.search(rb'seal-plugins|unsealed', err_b, re.I), err_b
    assert pid == before_pid, ('worker restarted on unsealed dir', before_pid, pid)
    print('PASS: unsealed plugin directory refused, worker stayed alive')

    # 6b. SHA-256 stat-cache invalidation on in-place overwrite (even with mtime restored)
    import shutil
    pp_parts = pp.split(':')
    copy_na = cwd / 'copy_na.jar'
    shutil.copyfile(pp_parts[1], copy_na)
    copy_pp = ':'.join([pp_parts[0], str(copy_na), *pp_parts[2:]])
    copy_flags = [copy_pp if x == pp else x for x in ep_flags] + [cwd / 'src/Clean.java']
    for rep in range(2):
        rc, out_b, err_b, h, _ = run_job(copy_flags, (1, 0))
        assert (rc, out_b, err_b, h) == ref_clean, (f'copy sealed JAR #{rep} failed', rc, err_b)
    orig_st = copy_na.stat()
    orig_bytes = copy_na.read_bytes()
    tampered = bytearray(orig_bytes)
    tampered[-1] ^= 0xFF
    with open(copy_na, 'r+b') as fh:
        fh.write(tampered)
    os.utime(copy_na, ns=(orig_st.st_atime_ns, orig_st.st_mtime_ns))
    rc, out_b, err_b, _, _ = run_job(copy_flags, (1, 0))
    assert rc != 0, ('tampered sealed JAR copy unexpectedly succeeded', rc, out_b, err_b)
    assert re.search(rb'seal-plugins|unsealed', err_b, re.I), err_b
    assert pid == before_pid, ('worker restarted on tampered JAR', before_pid, pid)
    print('PASS: SHA-256 stat-cache invalidated on same-size/same-mtime in-place tamper')

    # 7. Repeated jobs: parity + idle FDs + bounded RSS/HWM
    for i in range(12):
        args, ref = (clean_args, ref_clean) if i % 2 == 0 else (bug_args, ref_bug)
        rc, out_b, err_b, h, _ = run_job(args, (1, 0))
        assert (rc, out_b, err_b, h) == ref, (f'replay {i} mismatch', ref, (rc, out_b, err_b, h))
    for label, series in zip(('VmRSS', 'VmHWM'), zip(*samples[-12:])):
        print(f'{label} (KiB) over 12 jobs: first={series[0]} last={series[-1]} peak={max(series)}')
        assert max(series[6:]) <= max(series[:6]) + 64 * 1024, (label, series)
finally:
    try:
        pool('--shutdown').check_returncode()
        assert server.wait(timeout=15) == 0
    finally:
        if server.poll() is None:
            os.killpg(server.pid, 9)
            server.wait()

assert pool('--status').returncode != 0 and (pid is None or not Path(f'/proc/{pid}').exists()), pid
print('PASS: clean shutdown, 0 leaked PIDs, 0 idle .jar/ct.sym FDs')
print('PASS: test_javac_ep_aot_pool')
PY
