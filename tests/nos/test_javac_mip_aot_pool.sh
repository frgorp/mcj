#!/usr/bin/env bash
# Exercise a resident sealed AOT javac worker running an annotation processor
# (ModuleInterfaceProcessor) via -processor / -processorpath / -s over
# mcj-nos pool --exec on Linux.
#
# Skips cleanly (exit 0) when JDK 23+ (with jmods/jdk.compiler.jmod) or MIP_JAR
# is absent. Override paths via env vars:
#   JDK23, JDK_HOME, JAVA_HOME, MIP_JAR (processor JAR),
#   MIP_DEPS (optional colon-separated dependency JARs, e.g. annotations/javapoet/guava),
#   MIP_WORKER_BIN (optional prebuilt binary), MCJ, NOS, MCJ_JOBS, MCJ_CACHE_DIR.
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
    [[ -n "$candidate" && -f "$candidate/jmods/jdk.compiler.jmod" && -x "$candidate/bin/javac" ]] || continue
    ver=$("$candidate/bin/javac" -version 2>&1 || true)
    m=$(printf '%s\n' "$ver" | sed -nE 's/^javac ([0-9]+).*/\1/p' | head -n1)
    if [[ -n "$m" && "$m" -ge 23 ]]; then
        jdk=$(realpath "$candidate")
        major="$m"
        break
    fi
done

if [[ -z "$jdk" ]]; then
    echo 'SKIP: javac MIP AOT pool requires JDK 23+ with jmods/jdk.compiler.jmod (set JDK23)'
    exit 0
fi

mip_jar="${MIP_JAR:-}"
if [[ -z "$mip_jar" || ! -f "$mip_jar" ]]; then
    echo 'SKIP: javac MIP AOT pool requires MIP_JAR pointing to module_interface_processor.javac.jar'
    exit 0
fi

plugin_jars=("$(realpath "$mip_jar")")
dep_jars=()
if [[ -n "${MIP_DEPS:-}" ]]; then
    IFS=':' read -r -a raw_deps <<<"${MIP_DEPS}"
    for dj in "${raw_deps[@]}"; do
        [[ -n "$dj" ]] || continue
        if [[ ! -f "$dj" ]]; then
            echo "SKIP: MIP_DEPS entry missing: $dj"
            exit 0
        fi
        rd=$(realpath "$dj")
        plugin_jars+=("$rd")
        dep_jars+=("$rd")
    done
fi

t=$(mktemp -d "${TMPDIR:-/tmp}/javac-mip-aot.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export JAVA_HOME="$jdk" MCJ_CACHE_DIR="${MCJ_CACHE_DIR:-$t/cache}"
export MCJ_RUNTIME_DIR="${MCJ_RUNTIME_DIR:-$root/src/native/runtime}"
nos=$(realpath "${NOS:-$root/build/mcj-nos}")
worker="${MIP_WORKER_BIN:-}"

if [[ -z "$worker" ]]; then
    nice -n19 "$jdk/bin/javac" --release 17 -Xlint:all -Werror -d "$t/worker" \
        "$root/runner/McjNosToolWorker.java"
    "$jdk/bin/jar" cf "$t/worker.jar" -C "$t/worker" .
    seal_flags=()
    for pj in "${plugin_jars[@]}"; do
        seal_flags+=(--seal-plugins "$pj")
    done
    worker="$t/javac_mip_worker"
    nice -n19 "${MCJ:-$root/build/mcj}" aot --jdk-home "$jdk" --no-android \
        --release-version "$major" --gc=stw -O1 -j"${MCJ_JOBS:-4}" --main McjNosToolWorker \
        --keep com.sun.tools.javac.resources.compiler \
        --keep com.sun.tools.javac.resources.javac \
        --keep com.sun.tools.javac.resources.launcher \
        --keep com.sun.tools.javac.resources.ct \
        --keep com.sun.tools.javac.resources.version \
        --keep com.sun.tools.javac.platform.JDKPlatformProvider \
        --keep org.chromium.components.module_installer.builder.ModuleInterfaceProcessor \
        "${seal_flags[@]}" \
        "$t/worker.jar" -o "$worker"
fi
worker=$(realpath "$worker")
pp=$(IFS=:; echo "${plugin_jars[*]}")
dep_cp=$(IFS=:; echo "${dep_jars[*]}")

mkdir -p "$t"/{state,stubs_src/android/content,stubs_src/org/chromium/components/module_installer/{engine,builder},stubs_cls,src/demo,unsealed_src,unsealed_cls/META-INF/services}

cat >"$t/stubs_src/android/content/Context.java" <<'JAVA'
package android.content;
public class Context {}
JAVA

cat >"$t/stubs_src/org/chromium/components/module_installer/engine/InstallListener.java" <<'JAVA'
package org.chromium.components.module_installer.engine;
public interface InstallListener {}
JAVA

cat >"$t/stubs_src/org/chromium/components/module_installer/engine/InstallEngine.java" <<'JAVA'
package org.chromium.components.module_installer.engine;
public interface InstallEngine {}
JAVA

cat >"$t/stubs_src/org/chromium/components/module_installer/builder/Module.java" <<'JAVA'
package org.chromium.components.module_installer.builder;
import android.content.Context;
import org.chromium.components.module_installer.engine.InstallEngine;
import org.chromium.components.module_installer.engine.InstallListener;
public class Module<T> {
    public Module(String name, Class<T> iface, String impl) {}
    public Context getContext() { return null; }
    public boolean isInstalled() { return false; }
    public void install(InstallListener l) {}
    public void installDeferred() {}
    public void ensureNativeLoaded() {}
    public T getImpl() { return null; }
    public InstallEngine getInstallEngine() { return null; }
    public void setInstallEngine(InstallEngine e) {}
}
JAVA

"$jdk/bin/javac" --release 17 -d "$t/stubs_cls" \
    "$t/stubs_src/android/content/Context.java" \
    "$t/stubs_src/org/chromium/components/module_installer/engine/InstallListener.java" \
    "$t/stubs_src/org/chromium/components/module_installer/engine/InstallEngine.java" \
    "$t/stubs_src/org/chromium/components/module_installer/builder/Module.java"
"$jdk/bin/jar" cf "$t/stubs.jar" -C "$t/stubs_cls" .

cat >"$t/src/demo/SampleFeature.java" <<'JAVA'
package demo;
import org.chromium.components.module_installer.builder.ModuleInterface;
@ModuleInterface(module = "sample_feature", impl = "demo.SampleFeatureImpl")
public interface SampleFeature {
    String greet();
}
JAVA

cat >"$t/src/demo/SecondFeature.java" <<'JAVA'
package demo;
import org.chromium.components.module_installer.builder.ModuleInterface;
@ModuleInterface(module = "second_feature", impl = "demo.SecondFeatureImpl")
public interface SecondFeature {
    int count();
}
JAVA

cat >"$t/src/demo/BadFeature.java" <<'JAVA'
package demo;
import org.chromium.components.module_installer.builder.ModuleInterface;
@ModuleInterface(module = "bad_feature")
public interface BadFeature {}
JAVA

cat >"$t/src/demo/BadTarget.java" <<'JAVA'
package demo;
import org.chromium.components.module_installer.builder.ModuleInterface;
public class BadTarget {
    @ModuleInterface(module = "bad_target", impl = "demo.X")
    int notAType;
}
JAVA

cat >"$t/unsealed_src/UnsealedProcessor.java" <<'JAVA'
import java.util.Set;
import javax.annotation.processing.*;
import javax.lang.model.SourceVersion;
import javax.lang.model.element.TypeElement;
@SupportedAnnotationTypes("*")
public class UnsealedProcessor extends AbstractProcessor {
    public SourceVersion getSupportedSourceVersion() { return SourceVersion.latestSupported(); }
    public boolean process(Set<? extends TypeElement> a, RoundEnvironment r) { return false; }
}
JAVA
"$jdk/bin/javac" --release 17 -proc:none -d "$t/unsealed_cls" "$t/unsealed_src/UnsealedProcessor.java"
printf 'UnsealedProcessor\n' >"$t/unsealed_cls/META-INF/services/javax.annotation.processing.Processor"
"$jdk/bin/jar" cf "$t/unsealed.jar" -C "$t/unsealed_cls" .

cp_arg="$t/stubs.jar"
if [[ -n "$dep_cp" ]]; then
    cp_arg="$dep_cp:$t/stubs.jar"
fi

cd "$t"
nice -n19 python3 -I - "$nos" "$worker" "$jdk/bin/javac" "$pp" "$cp_arg" <<'PY'
import ctypes, hashlib, os, re, shutil, subprocess, sys, time
from pathlib import Path

assert ctypes.CDLL(None).prctl(36, 1, 0, 0, 0) == 0  # PR_SET_CHILD_SUBREAPER
nos, worker, javac, pp, cp_arg = sys.argv[1:]
cwd = Path.cwd()
proc_cls = 'org.chromium.components.module_installer.builder.ModuleInterfaceProcessor'
mip_flags = ['--release', '17', '-processor', proc_cls, '-processorpath', pp, '-cp', cp_arg]


def hashes(out):
    if not out.exists():
        return {}
    return {str(p.relative_to(out)): hashlib.sha256(p.read_bytes()).hexdigest()
            for p in sorted(out.rglob('*')) if p.is_file()}


def pool(action, *args):
    return subprocess.run([nos, 'pool', action, 'state', *args], capture_output=True, timeout=60)


pid, jmods, samples, jobs = None, None, [], 0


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


def jdk_ref(args, name):
    gen = Path(f'ref_gen_{name}')
    cls = Path(f'ref_cls_{name}')
    gen.mkdir(); cls.mkdir()
    r = subprocess.run([javac, '-s', gen, '-d', cls, *args], capture_output=True, timeout=60)
    return r.returncode, r.stdout, r.stderr, hashes(gen), hashes(cls)


def run_job(args):
    global jobs
    jobs += 1
    gen = Path(f'aot_gen_{jobs}')
    cls = Path(f'aot_cls_{jobs}')
    gen.mkdir(); cls.mkdir()
    r = pool('run', '--cwd', cwd, '--', '-s', gen, '-d', cls, *args)
    samples.append(idle())
    return r.returncode, r.stdout, r.stderr, hashes(gen), hashes(cls)


cmd = [
    nos, 'pool', 'start', 'state', '-W', '1', '--exec', worker,
    '--exec-arg', '--mcj-gc-arena=100M',
    '--exec-arg', '--aot',
    '--exec-arg', '--warm-jdk',
    '--exec-arg', '--cache-jars',
    '--exec-arg', '--cache-max-mb', '--exec-arg', '64',
]
server = subprocess.Popen(cmd, start_new_session=True)
try:
    deadline = time.monotonic() + 30
    while pool('--status').returncode != 0:
        assert server.poll() is None and time.monotonic() < deadline, 'pool failed to start'
        time.sleep(0.05)

    # 1. Explicit -processor: bit-exact generated .java and compiled .class SHA-256 + stdout/stderr.
    s1 = mip_flags + [cwd / 'src/demo/SampleFeature.java']
    ref1 = jdk_ref(s1, 'sample')
    assert ref1[0] == 0 and 'demo/SampleFeatureModule.java' in ref1[3], ref1
    assert {'demo/SampleFeature.class', 'demo/SampleFeatureModule.class'} == set(ref1[4]), ref1
    for rep in range(2):
        got = run_job(s1)
        assert got == ref1, (f'sample #{rep} mismatch', ref1, got)
    print('OK: SampleFeature bit-exact generated .java + compiled .class SHA-256 (explicit -processor)')

    # 2. Second @ModuleInterface target in the same worker (no cross-job state leakage).
    s2 = mip_flags + [cwd / 'src/demo/SecondFeature.java']
    ref2 = jdk_ref(s2, 'second')
    assert ref2[0] == 0 and 'demo/SecondFeatureModule.java' in ref2[3], ref2
    assert run_job(s2) == ref2
    print('OK: SecondFeature bit-exact parity, no cross-job state leakage')

    # 3. Bad @ModuleInterface usages (missing required element, invalid @Target): exact stderr,
    # no generated .java/.class, worker stays healthy.
    before_pid = pid
    for name in ('BadFeature', 'BadTarget'):
        bad_args = mip_flags + [cwd / f'src/demo/{name}.java']
        ref_bad = jdk_ref(bad_args, name)
        assert ref_bad[0] != 0 and b'error:' in ref_bad[2] and not ref_bad[3] and not ref_bad[4], ref_bad
        got_bad = run_job(bad_args)
        assert got_bad == ref_bad, (f'{name} mismatch', ref_bad, got_bad)
        assert pid == before_pid, ('worker restarted on bad annotation', name, before_pid, pid)
    assert run_job(s1) == ref1, 'worker unhealthy after bad @ModuleInterface'
    print('OK: bad @ModuleInterface exact diagnostics, no partial outputs, worker healthy')

    # 4. Unsealed processor JAR and directory refused; tampered sealed JAR copy refused.
    uns_jar_args = ['--release', '17', '-processor', 'UnsealedProcessor', '-processorpath',
                    'unsealed.jar', '-cp', cp_arg, cwd / 'src/demo/SampleFeature.java']
    rc, _, err, hg, hc = run_job(uns_jar_args)
    assert rc != 0 and re.search(rb'seal-plugins|unsealed', err, re.I) and not hg and not hc, (rc, err)
    assert pid == before_pid

    uns_dir_args = ['--release', '17', '-processor', 'UnsealedProcessor', '-processorpath',
                    'unsealed_cls', '-cp', cp_arg, cwd / 'src/demo/SampleFeature.java']
    rc, _, err, hg, hc = run_job(uns_dir_args)
    assert rc != 0 and re.search(rb'seal-plugins|unsealed', err, re.I) and not hg and not hc, (rc, err)
    assert pid == before_pid

    pp_parts = pp.split(':')
    copy_mip = cwd / 'copy_mip.jar'
    shutil.copyfile(pp_parts[0], copy_mip)
    copy_pp = ':'.join([str(copy_mip), *pp_parts[1:]])
    copy_args = ['--release', '17', '-processor', proc_cls, '-processorpath', copy_pp, '-cp', cp_arg,
                 cwd / 'src/demo/SampleFeature.java']
    assert run_job(copy_args) == ref1
    st = copy_mip.stat()
    data = bytearray(copy_mip.read_bytes())
    data[-1] ^= 0xFF
    with open(copy_mip, 'r+b') as fh:
        fh.write(data)
    os.utime(copy_mip, ns=(st.st_atime_ns, st.st_mtime_ns))
    rc, _, err, hg, hc = run_job(copy_args)
    assert rc != 0 and re.search(rb'seal-plugins|unsealed', err, re.I) and not hg and not hc, (rc, err)
    assert pid == before_pid
    assert run_job(s1) == ref1, 'worker unhealthy after unsealed processor refusal'
    print('OK: unsealed processor JAR/dir and tampered copy refused, worker healthy')

    # 5. Repeated 12-job soak: parity + bounded RSS/HWM + constant unique .jmod FDs.
    for i in range(12):
        args, ref = (s1, ref1) if i % 2 == 0 else (s2, ref2)
        assert run_job(args) == ref
    for label, series in zip(('VmRSS', 'VmHWM'), zip(*samples[-12:])):
        print(f'{label} (KiB) over 12 jobs: first={series[0]} last={series[-1]} peak={max(series)}')
        assert max(series[6:]) <= max(series[:6]) + 32 * 1024, (label, series)
    print(f'jmod FDs (constant, unique): {len(jmods)}')
finally:
    try:
        pool('--shutdown').check_returncode()
        assert server.wait(timeout=15) == 0
    finally:
        if server.poll() is None:
            os.killpg(server.pid, 9)
            server.wait()

assert pool('--status').returncode != 0 and (pid is None or not Path(f'/proc/{pid}').exists()), pid
assert not Path('/proc/thread-self/children').read_text().strip(), 'leaked child process'
print('PASS: test_javac_mip_aot_pool')
PY
