#!/usr/bin/env bash
# End-to-end validation for runner/McjNosTurbineWorker.java (JVM, optional AOT,
# and optional live mcj-nos pool --exec).
#
# Environment variables:
#   TURBINE            Path to turbine.jar (required; skips cleanly if unset/missing).
#   JAVA_HOME          Path to JDK 21+ with lib/ct.sym (required; skips cleanly if unset/missing).
#   MCJ                Optional path to mcj binary (default: ../../build/mcj if executable).
#   TURBINE_WORKER_BIN Optional prebuilt AOT McjNosTurbineWorker binary (skips rebuild).
#   NOS                Optional path to mcj-nos binary supporting pool --exec
#                      (default: ../../build/mcj-nos if executable).
set -euo pipefail
umask 077

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)

if [[ -z "${TURBINE:-}" || ! -f "${TURBINE:-}" ]]; then
    echo "SKIP: TURBINE env var not set to an existing turbine.jar"
    exit 0
fi
if [[ -z "${JAVA_HOME:-}" || ! -x "${JAVA_HOME:-}/bin/javac" || ! -f "${JAVA_HOME:-}/lib/ct.sym" ]]; then
    echo "SKIP: JAVA_HOME env var not set to a JDK 21+ with lib/ct.sym"
    exit 0
fi

jdk=$(realpath "$JAVA_HOME")
turbine=$(realpath "$TURBINE")
javac_ver=$(env -u _JAVA_OPTIONS -u JAVA_TOOL_OPTIONS "$jdk/bin/javac" -version 2>&1 | awk '/^javac /{print $2; exit}' | cut -d. -f1)
if [[ -z "$javac_ver" || "$javac_ver" -lt 21 ]]; then
    echo "SKIP: JAVA_HOME must be JDK 21+ (found javac $javac_ver)"
    exit 0
fi

mcj=${MCJ:-$repo/build/mcj}
[[ -x "$mcj" ]] || mcj=""
if [[ -n "$mcj" ]]; then mcj=$(realpath "$mcj"); fi

aot_bin=${TURBINE_WORKER_BIN:-}
if [[ -n "$aot_bin" ]]; then aot_bin=$(realpath "$aot_bin"); fi

nos=${NOS:-$repo/build/mcj-nos}
[[ -x "$nos" ]] || nos=""
if [[ -n "$nos" ]]; then
    nos=$(realpath "$nos")
    if ! "$nos" pool --help 2>&1 | grep -q -- '--exec'; then
        nos=""
    fi
fi

t=$(mktemp -d "${TMPDIR:-/tmp}/nos-turbine.XXXXXXXX")
cleanup() {
    if [[ -n "$nos" ]]; then
        [[ -d "$t/pool_state" ]] && "$nos" pool --shutdown "$t/pool_state" >/dev/null 2>&1 || true
        [[ -d "$t/pool_state_ast" ]] && "$nos" pool --shutdown "$t/pool_state_ast" >/dev/null 2>&1 || true
    fi
    rm -rf "$t"
}
trap cleanup EXIT

mkdir -p "$t/cls" "$t/dep" "$t/job dir" "$t/out"
echo "Compiling McjNosTurbineWorker.java with javac --release 21..."
"$jdk/bin/javac" --release 21 -Xlint:all -Werror -cp "$turbine" -d "$t/cls" \
    "$repo/runner/McjNosTurbineWorker.java"
"$jdk/bin/jar" cf "$t/worker.jar" -C "$t/cls" .

# Build tiny dependency classes for parity, shadowing, and invalidation tests.
mkdir -p "$t/depsrc/lib" "$t/depsrc/tr"
cat > "$t/depsrc/lib/Base.java" <<'EOF'
package lib;
public class Base {
    public static final String REV = "REV1";
}
EOF
cat > "$t/depsrc/lib/A.java" <<'EOF'
package lib;
public class A {
    public static final int VAL = 1;
}
EOF
cat > "$t/depsrc/lib/B.java" <<'EOF'
package lib;
public class B {
    public static final int VAL = 2;
}
EOF
cat > "$t/depsrc/tr/Hidden.java" <<'EOF'
package tr;
public class Hidden {
    public static final int X = 7;
}
EOF
"$jdk/bin/javac" --release 17 -d "$t/dep" \
    "$t/depsrc/lib/Base.java" "$t/depsrc/lib/A.java" "$t/depsrc/lib/B.java" "$t/depsrc/tr/Hidden.java"

if [[ -z "$aot_bin" && -n "$mcj" ]]; then
    echo "Building AOT McjNosTurbineWorker (-O1 --gc=stw)..."
    aot_bin="$t/turbine_worker_aot"
    MCJ_CACHE_DIR="$t/mcj-cache" JAVA_HOME="$jdk" "$mcj" aot \
        --main McjNosTurbineWorker --jdk-home "$jdk" --no-android --gc=stw -O1 \
        --no-bake-plugins "$t/worker.jar" "$turbine" -o "$aot_bin"
fi

python3 - "$t" "$jdk" "$turbine" "$t/worker.jar" "${aot_bin:-}" "${nos:-}" <<'PY'
import hashlib, io, os, re, struct, subprocess, sys, zipfile
from pathlib import Path

root = Path(sys.argv[1])
jdk = sys.argv[2]
turbine = sys.argv[3]
worker_jar = sys.argv[4]
aot_bin = sys.argv[5]
nos = sys.argv[6]

cwd = root / "job dir"
dep = root / "dep"
base_cls = (dep / "lib/Base.class").read_bytes()
a_cls = (dep / "lib/A.class").read_bytes()
b_cls = (dep / "lib/B.class").read_bytes()
hidden_cls = (dep / "tr/Hidden.class").read_bytes()

def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()

def make_jar(entries, compress=zipfile.ZIP_DEFLATED):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", compression=compress) as z:
        for name, data in entries:
            z.writestr(name, data)
    return buf.getvalue()

# Seed jars: transitive vs direct precedence + shadowing + srcjar.
(cwd / "direct_a.jar").write_bytes(make_jar([
    ("lib/A.class", a_cls),
    ("lib/Base.class", base_cls.replace(b"REV1", b"DIRA")),
    ("META-INF/TRANSITIVE/lib/B.turbine", b_cls),
]))
(cwd / "direct_b.jar").write_bytes(make_jar([
    ("lib/B.class", b_cls),
    ("lib/Base.class", base_cls.replace(b"REV1", b"DIRB")),
    ("META-INF/TRANSITIVE/tr/Hidden.turbine", hidden_cls),
]))
(cwd / "extra.srcjar").write_bytes(make_jar([
    ("gen/Extra.java", b"package gen; public interface Extra { int K = 9; }\n"),
    ("README.txt", b"ignored\n"),
]))

(cwd / "src").mkdir()
(cwd / "out").mkdir()
ref_dir = root / "ref_snap"
ref_dir.mkdir()
CORE_EXTS = ("jar", "gensrc.jar", "jdeps", "manifest")
BAZEL_EXTS = ("jar", "hjar", "gensrc.jar", "res.jar", "jdeps", "manifest")
(cwd / "src/Use.java").write_text(
    "package app;\n"
    "import gen.Extra;\n"
    "import lib.A;\n"
    "import lib.B;\n"
    "import lib.Base;\n"
    "import tr.Hidden;\n"
    "public class Use extends Base implements Extra {\n"
    "    public static final String S = Base.REV;\n"
    "    public static final int SUM = A.VAL + B.VAL + Hidden.X + Extra.K;\n"
    "    public A make(B b) { return null; }\n"
    "}\n"
)
(cwd / "srcs.list").write_text("src/Use.java\n")

app_params = cwd / "app.params"
app_params.write_text("\n".join([
    "--classpath", "direct_a.jar", "direct_b.jar",
    "--source_jars", "extra.srcjar",
    "--sources", "@srcs.list",
    "--javacopts", "--release", "17", "--",
    "--output", "out/app.jar",
    "--gensrc_output", "out/app.gensrc.jar",
    "--output_deps", "out/app.jdeps",
    "--output_manifest_proto", "out/app.manifest",
]) + "\n")

bazel_params = cwd / "bazel.params"
bazel_params.write_text("\n".join([
    "--classpath", "direct_a.jar", "direct_b.jar",
    "--source_jars", "extra.srcjar",
    "--sources", "@srcs.list",
    "--target_label", "//app:use",
    "--injecting_rule_kind", "java_library",
    "--javacopts", "--release", "17", "--",
    "--output", "out/bazel.jar",
    "--header_compilation_output", "out/bazel.hjar",
    "--gensrc_output", "out/bazel.gensrc.jar",
    "--resource_output", "out/bazel.res.jar",
    "--output_deps", "out/bazel.jdeps",
    "--output_manifest_proto", "out/bazel.manifest",
]) + "\n")

def clear_outs(stem, exts):
    for ext in exts:
        p = cwd / f"out/{stem}.{ext}"
        if p.exists():
            p.unlink()

def clear_app_outs():
    clear_outs("app", CORE_EXTS)

def jar_semantic_eq(path_a, path_b):
    with zipfile.ZipFile(path_a) as za, zipfile.ZipFile(path_b) as zb:
        assert za.namelist() == zb.namelist(), (za.namelist(), zb.namelist())
        for name in za.namelist():
            ba, bb = za.read(name), zb.read(name)
            if name == "META-INF/MANIFEST.MF":
                la = sorted(l for l in ba.decode().splitlines() if l)
                lb = sorted(l for l in bb.decode().splitlines() if l)
                assert la == lb, (la, lb)
            else:
                assert ba == bb, name

# Reference outputs from cold JDK turbine.
clean_env = {"PATH": "/usr/bin:/bin", "JAVA_HOME": jdk}
subprocess.run(
    [f"{jdk}/bin/java", "-cp", turbine, "com.google.turbine.main.Main", "@app.params"],
    cwd=cwd, check=True, env=clean_env,
)
for ext in CORE_EXTS:
    (ref_dir / f"app.{ext}").write_bytes((cwd / f"out/app.{ext}").read_bytes())
subprocess.run(
    [f"{jdk}/bin/java", "-cp", turbine, "com.google.turbine.main.Main", "@bazel.params"],
    cwd=cwd, check=True, env=clean_env,
)
for ext in BAZEL_EXTS:
    (ref_dir / f"bazel.{ext}").write_bytes((cwd / f"out/bazel.{ext}").read_bytes())
ref_help = subprocess.run(
    [f"{jdk}/bin/java", "-cp", turbine, "com.google.turbine.main.Main", "--help"],
    cwd=cwd, capture_output=True, env=clean_env,
)

def field(data):
    return struct.pack(">I", len(data)) + data

def recv_exact(stream, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = stream.read(n - len(buf))
        if not chunk:
            raise RuntimeError(f"unexpected EOF after {len(buf)}/{n} bytes")
        buf.extend(chunk)
    return bytes(buf)

class Worker:
    def __init__(self, cmd, env, allowed_jars):
        self.proc = subprocess.Popen(
            cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env
        )
        self.allowed_jars = set(allowed_jars)

    def call(self, args, env_pairs=()):
        body = field(str(cwd).encode()) + struct.pack(">I", len(env_pairs))
        body += b"".join(field(e.encode()) for e in env_pairs)
        body += b"".join(a.encode() + b"\0" for a in args)
        self.proc.stdin.write(field(body))
        self.proc.stdin.flush()
        size, = struct.unpack(">I", recv_exact(self.proc.stdout, 4))
        reply = recv_exact(self.proc.stdout, size)
        status, out_len = struct.unpack(">II", reply[:8])
        return status, reply[8:8 + out_len], reply[8 + out_len:]

    def check_idle_fds(self):
        for fd in Path(f"/proc/{self.proc.pid}/fd").iterdir():
            try:
                target = os.readlink(fd)
            except FileNotFoundError:
                continue
            if re.search(r"(\.jar|\.srcjar|\.java|ct\.sym)( \(deleted\))?$", target, re.I):
                assert target in self.allowed_jars, f"leaked FD {fd} -> {target}"

    def close(self):
        self.proc.stdin.close()
        try:
            rc = self.proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
            raise
        err = self.proc.stderr.read().decode(errors="replace")
        assert rc == 0, f"worker exited {rc}, stderr={err!r}"

STAT_RE = re.compile(
    rb"(?m)^CACHE hits=(\d+) misses=(\d+) evictions=(\d+) bytes=(\d+) ctsym_hits=(\d+) ctsym_misses=(\d+)\n"
)

def parse_stats(err):
    m = STAT_RE.search(err)
    assert m, f"missing CACHE trailer in {err!r}"
    return tuple(map(int, m.groups())), err[:m.start()] + err[m.end():]

def check_processor_paths(w):
    # The worker process runs outside the job directory. A cold Turbine CLI
    # sees the relative JAR name, which is part of the transitive classfile.
    (cwd / 'Generate.java').write_text('''
import java.util.Set;
import javax.annotation.processing.*;
import javax.lang.model.SourceVersion;
import javax.lang.model.element.TypeElement;
@SupportedAnnotationTypes("*") @SupportedSourceVersion(SourceVersion.RELEASE_17)
public class Generate extends AbstractProcessor {
    private boolean done;
    public boolean process(Set<? extends TypeElement> annotations, RoundEnvironment round) {
        if (!done) {
            done = true;
            try (var w = processingEnv.getFiler().createSourceFile("app.Generated").openWriter()) {
                w.write("package app; public class Generated extends lib.Base {}");
            } catch (java.io.IOException e) { throw new RuntimeException(e); }
        }
        return false;
    }
}
''')
    subprocess.run([f'{jdk}/bin/javac', '--release', '17', '-d', 'processor', 'Generate.java'],
                   cwd=cwd, env=clean_env, check=True)
    (cwd / 'processor.jar').write_bytes(make_jar([
        ('Generate.class', (cwd / 'processor/Generate.class').read_bytes())]))
    # Use the same cached bytes under different logical names, then repeat.
    for jar in ('direct_a.jar', str(cwd / 'direct_a.jar'), 'direct_a.jar'):
        args = ['--processors', 'Generate', '--processorpath', 'processor.jar',
                '--classpath', jar, '--sources', 'src/OnlyA.java', '--javacopts', '--release', '17', '--',
                '--output', 'out/ap.jar', '--output_deps', 'out/ap.jdeps', '--gensrc_output', 'out/ap.srcjar']
        subprocess.run([f'{jdk}/bin/java', '-cp', turbine, 'com.google.turbine.main.Main', *args],
                       cwd=cwd, env=clean_env, check=True)
        with zipfile.ZipFile(cwd / 'out/ap.jar') as z:
            assert 'app/Generated.class' in z.namelist()
            stub = z.read('META-INF/TRANSITIVE/lib/Base.turbine')
            assert b'TurbineTransitiveJar' in stub and jar.encode() in stub
        files = [cwd / f'out/ap.{ext}' for ext in ('jar', 'jdeps', 'srcjar')]
        expected = [sha(f) for f in files]
        for f in files:
            f.unlink()
        status, out, err = w.call(args)
        assert status == 0 and not out and not parse_stats(err)[1], (status, out, err)
        assert [sha(f) for f in files] == expected, jar
        w.check_idle_fds()


def run_suite(label, base_cmd, allowed_jars):
    print(f"=== Running suite: {label} ===")
    w = Worker(
        [*base_cmd, "--warm-release", "17", "--cache-max-mb", "1", "--cache-stats"],
        env={"PATH": "/usr/bin:/bin", "JAVA_HOME": jdk},
        allowed_jars=allowed_jars,
    )
    try:
        # 1. Exact SHA-256 parity + warm ct.sym hit on first job.
        clear_app_outs()
        st, so, se = w.call(["@app.params"])
        assert st == 0 and not so, (st, so, se)
        s1, diag1 = parse_stats(se)
        assert not diag1, diag1
        assert s1[0] == 0 and s1[1] == 2 and s1[4] == 1 and s1[5] == 1, s1
        for ext in CORE_EXTS:
            assert sha(cwd / f"out/app.{ext}") == sha(ref_dir / f"app.{ext}"), f"{label} mismatch on .{ext}"
        w.check_idle_fds()

        # 2. Repeat job + Bazel-style flags (--target_label, --header_compilation_output, --resource_output).
        clear_outs("bazel", BAZEL_EXTS)
        st, so, se = w.call(["@bazel.params"])
        assert st == 0 and not so, (st, so, se)
        s2, _ = parse_stats(se)
        assert s2 == (2, 2, 0, s1[3], 2, 1), (s1, s2)
        for ext in ("gensrc.jar", "jdeps", "manifest"):
            assert sha(cwd / f"out/bazel.{ext}") == sha(ref_dir / f"bazel.{ext}"), f"{label} bazel mismatch on .{ext}"
        if label == "jvm":
            for ext in ("jar", "hjar", "res.jar"):
                assert sha(cwd / f"out/bazel.{ext}") == sha(ref_dir / f"bazel.{ext}"), f"{label} bazel mismatch on .{ext}"
        else:
            # Matches stateless AOT turbine: every class/transitive entry is byte-identical;
            # Attributes.write hash-orders non-version lines, and empty ZipOutputStream is 0 bytes.
            jar_semantic_eq(cwd / "out/bazel.jar", ref_dir / "bazel.jar")
            jar_semantic_eq(cwd / "out/bazel.hjar", ref_dir / "bazel.hjar")
            assert (cwd / "out/bazel.res.jar").stat().st_size in (0, 22)
        w.check_idle_fds()

        # 3. Compile error survival: error does not drop cache.
        (cwd / "src/Bad.java").write_text("package app; public class Bad extends DoesNotExist {}\n")
        st, so, se = w.call([
            "--classpath", "direct_a.jar", "direct_b.jar",
            "--sources", "src/Bad.java",
            "--javacopts", "--release", "17", "--",
            "--output", f"{label}_bad.jar",
        ])
        assert st == 1 and not so, (st, so, se)
        s3, diag3 = parse_stats(se)
        assert b"DoesNotExist" in diag3, diag3
        assert s3[0] == 4 and s3[1] == 2, s3
        w.check_idle_fds()

        # 4. Invalidation on (mtime_ns, inode, size).
        (cwd / "src/Inv.java").write_text("package app; public class Inv { public static final String X = lib.Base.REV; }\n")
        mut = cwd / "mut.jar"
        def compile_mut(tag):
            oj = cwd / f"{label}_mut_{tag}.jar"
            st, so, se = w.call([
                "--classpath", "mut.jar",
                "--sources", "src/Inv.java",
                "--javacopts", "--release", "17", "--",
                "--output", oj.name,
            ])
            assert st == 0 and not so, (tag, st, so, se)
            s, _ = parse_stats(se)
            w.check_idle_fds()
            with zipfile.ZipFile(oj) as z:
                return z.read("app/Inv.class"), s

        # Initial REV1 (same length, stored for deterministic size).
        mut.write_bytes(make_jar([("lib/Base.class", base_cls.replace(b"REV1", b"R001"))], zipfile.ZIP_STORED))
        st0 = mut.stat()
        cls, sm1 = compile_mut("1")
        assert b"R001" in cls, cls

        # 4a. Same size, same inode, bumped mtime_ns (+123456 ns).
        data2 = make_jar([("lib/Base.class", base_cls.replace(b"REV1", b"R002"))], zipfile.ZIP_STORED)
        assert len(data2) == st0.st_size
        with open(mut, "r+b") as f:
            f.write(data2)
        os.utime(mut, ns=(st0.st_atime_ns, st0.st_mtime_ns + 123456))
        cls, sm2 = compile_mut("2")
        assert b"R002" in cls and sm2[1] == sm1[1] + 1, (sm1, sm2)

        # 4b. Same size, identical mtime_ns, NEW inode (temp + os.replace).
        st2 = mut.stat()
        data3 = make_jar([("lib/Base.class", base_cls.replace(b"REV1", b"R003"))], zipfile.ZIP_STORED)
        assert len(data3) == st2.st_size
        tmp_mut = cwd / "mut.jar.tmp"
        tmp_mut.write_bytes(data3)
        os.utime(tmp_mut, ns=(st2.st_atime_ns, st2.st_mtime_ns))
        os.replace(tmp_mut, mut)
        assert mut.stat().st_ino != st2.st_ino
        cls, sm3 = compile_mut("3")
        assert b"R003" in cls and sm3[1] == sm2[1] + 1, (sm2, sm3)

        # 4c. Different size (add extra resource).
        data4 = make_jar([
            ("lib/Base.class", base_cls.replace(b"REV1", b"R004")),
            ("pad.bin", b"1234567890"),
        ], zipfile.ZIP_STORED)
        mut.write_bytes(data4)
        cls, sm4 = compile_mut("4")
        assert b"R004" in cls and sm4[1] == sm3[1] + 1, (sm3, sm4)

        # 5. LRU eviction under --cache-max-mb 1.
        pad1 = os.urandom(650 * 1024)
        pad2 = os.urandom(650 * 1024)
        pad_big = os.urandom(1200 * 1024)
        (cwd / "big1.jar").write_bytes(make_jar([("lib/A.class", a_cls), ("p.bin", pad1)], zipfile.ZIP_STORED))
        (cwd / "big2.jar").write_bytes(make_jar([("lib/A.class", a_cls), ("p.bin", pad2)], zipfile.ZIP_STORED))
        (cwd / "huge.jar").write_bytes(make_jar([("lib/A.class", a_cls), ("p.bin", pad_big)], zipfile.ZIP_STORED))
        (cwd / "src/OnlyA.java").write_text("package app; public class OnlyA { public static final int V = lib.A.VAL; }\n")
        for jar in ("big1.jar", "big2.jar", "huge.jar", "big1.jar"):
            st, so, se = w.call([
                "--classpath", jar, "--sources", "src/OnlyA.java",
                "--javacopts", "--release", "17", "--", "--output", f"{label}_ev.jar",
            ])
            assert st == 0 and not so, (jar, st, so, se)
            sev, _ = parse_stats(se)
            assert sev[3] <= (1 << 20), (jar, sev)
            w.check_idle_fds()
        assert sev[2] > 0, f"expected LRU evictions, got {sev}"

        # This script's AOT binary has no sealed processors; the JVM can load the fixture.
        if label == 'jvm':
            check_processor_paths(w)

        # 6. Fallback (--help) matches Main.main exit code and does not corrupt framing.
        st, so, se = w.call(["--help"])
        assert st == ref_help.returncode and not so, (st, so, se)
        _, diag_h = parse_stats(se)
        assert diag_h == ref_help.stderr, (diag_h[:200], ref_help.stderr[:200])
        clear_app_outs()
        st, so, se = w.call(["@app.params"])
        assert st == 0 and sha(cwd / "out/app.jar") == sha(ref_dir / "app.jar")
        w.check_idle_fds()
    finally:
        w.close()

    # 7. Per-job JAVA_HOME override (worker started with no JAVA_HOME, no --warm-release).
    w2 = Worker(
        [*base_cmd, "--cache-stats"],
        env={"PATH": "/usr/bin:/bin"},
        allowed_jars=allowed_jars,
    )
    try:
        clear_app_outs()
        st, so, se = w2.call(["@app.params"], env_pairs=(f"JAVA_HOME={jdk}",))
        assert st == 0 and not so, (st, so, se)
        s_env, _ = parse_stats(se)
        assert s_env[5] == 1, s_env
        assert sha(cwd / "out/app.jar") == sha(ref_dir / "app.jar")
        w2.check_idle_fds()
    finally:
        w2.close()

    # 8. --no-cache mode.
    w3 = Worker(
        [*base_cmd, "--no-cache"],
        env={"PATH": "/usr/bin:/bin", "JAVA_HOME": jdk},
        allowed_jars=allowed_jars,
    )
    try:
        clear_app_outs()
        st, so, se = w3.call(["@app.params"])
        assert st == 0 and not so and not se, (st, so, se)
        assert sha(cwd / "out/app.jar") == sha(ref_dir / "app.jar")
        w3.check_idle_fds()
    finally:
        w3.close()
    print(f"PASS: {label}")

AST_STAT_RE = re.compile(
    rb"(?m)^CACHE hits=(\d+) misses=(\d+) evictions=(\d+) bytes=(\d+) "
    rb"ctsym_hits=(\d+) ctsym_misses=(\d+) "
    rb"ast_hits=(\d+) ast_misses=(\d+) ast_evictions=(\d+) ast_bytes=(\d+)\n"
)

def parse_ast_stats(err):
    m = AST_STAT_RE.search(err)
    assert m, f"missing CACHE ast_* trailer in {err!r}"
    return tuple(map(int, m.groups())), err[:m.start()] + err[m.end():]

def run_ast_suite(label, base_cmd, allowed_jars):
    print(f"=== Running AST cache suite: {label} ===")
    ast_dir = cwd / f"ast_{label}"
    ast_dir.mkdir(exist_ok=True)
    rel = ast_dir.name
    f_a = ast_dir / "A.java"
    f_b = ast_dir / "B.java"
    f_c = ast_dir / "C.java"
    sj = ast_dir / "gen.srcjar"

    def ref_compile(tag, sources, srcjars=(), manifest=False):
        rj = root / f"ast_ref_{label}_{tag}.jar"
        rs = root / f"ast_ref_{label}_{tag}.gensrc.jar"
        rm = root / f"ast_ref_{label}_{tag}.manifest"
        cmd = [f"{jdk}/bin/java", "-cp", turbine, "com.google.turbine.main.Main",
               "--sources", *sources]
        if srcjars:
            cmd += ["--source_jars", *srcjars]
        cmd += ["--javacopts", "--release", "17", "--",
                "--output", str(rj), "--gensrc_output", str(rs)]
        if manifest:
            cmd += ["--output_manifest_proto", str(rm)]
        subprocess.run(cmd, cwd=cwd, check=True, env=clean_env)
        return sha(rj), sha(rs), (sha(rm) if manifest else None)

    def w_compile(w, tag, sources, srcjars=(), manifest=False, expect_ok=True):
        wj = cwd / f"out/ast_{label}_{tag}.jar"
        ws = cwd / f"out/ast_{label}_{tag}.gensrc.jar"
        wm = cwd / f"out/ast_{label}_{tag}.manifest"
        for p in (wj, ws, wm):
            if p.exists(): p.unlink()
        args = ["--sources", *sources]
        if srcjars:
            args += ["--source_jars", *srcjars]
        args += ["--javacopts", "--release", "17", "--",
                 "--output", f"out/{wj.name}", "--gensrc_output", f"out/{ws.name}"]
        if manifest:
            args += ["--output_manifest_proto", f"out/{wm.name}"]
        st, so, se = w.call(args)
        assert not so, (tag, so)
        s, diag = parse_ast_stats(se)
        assert s[9] <= (1 << 20), (tag, s)
        w.check_idle_fds()
        if expect_ok:
            assert st == 0 and not diag, (tag, st, diag)
            rj, rs, rm = ref_compile(tag, sources, srcjars, manifest=manifest)
            assert sha(wj) == rj, f"{label}/{tag} jar mismatch"
            assert sha(ws) == rs, f"{label}/{tag} gensrc mismatch"
            if manifest:
                assert sha(wm) == rm, f"{label}/{tag} manifest mismatch"
        else:
            assert st == 1 and diag, (tag, st, diag)
        return s, diag

    w = Worker(
        [*base_cmd, "--warm-release", "17", "--cache-asts", "--ast-cache-max-mb", "1", "--cache-stats"],
        env=clean_env,
        allowed_jars=allowed_jars,
    )
    try:
        # Initial 2 files + 1 srcjar.
        f_a.write_text('package p; public class A { public static final String V = "V001"; int f() { return 1; } }\n')
        f_b.write_text('package p; public class B { public A a; public g.G g; }\n')
        sj.write_bytes(make_jar([("g/G.java", b"package g; public interface G { int K = 1; }\n")]))
        srcs = [f"{rel}/A.java", f"{rel}/B.java"]
        s0, _ = w_compile(w, "init", srcs, [f"{rel}/gen.srcjar"], manifest=True)
        assert (s0[6], s0[7]) == (0, 3), s0

        # Repeat: all 3 hit.
        s1, _ = w_compile(w, "rep", srcs, [f"{rel}/gen.srcjar"])
        assert (s1[6], s1[7]) == (3, 3), s1

        # (a) 1-file body edit (same signature, different size/mtime).
        f_a.write_text('package p; public class A { public static final String V = "V001"; int f() { return 1 + 2 + 3; } }\n')
        sa, _ = w_compile(w, "body", srcs, [f"{rel}/gen.srcjar"])
        assert (sa[6] - s1[6], sa[7] - s1[7]) == (2, 1), (s1, sa)

        # (b) 1-file signature edit + srcjar edit.
        f_a.write_text('package p; public class A { public static final String V = "V002"; public String extra(int x) { return ""; } }\n')
        sj.write_bytes(make_jar([("g/G.java", b"package g; public interface G { int K = 2; long m(); }\n")]))
        sb, _ = w_compile(w, "sig", srcs, [f"{rel}/gen.srcjar"])
        assert (sb[6] - sa[6], sb[7] - sa[7]) == (1, 2), (sa, sb)

        # (c) File addition.
        f_c.write_text('package p; public class C extends A {}\n')
        srcs3 = [f"{rel}/A.java", f"{rel}/B.java", f"{rel}/C.java"]
        sc, _ = w_compile(w, "add", srcs3, [f"{rel}/gen.srcjar"])
        assert (sc[6] - sb[6], sc[7] - sb[7]) == (3, 1), (sb, sc)

        # (d) File deletion: calling with deleted file fails & evicts stale entry; then drop it.
        bytes_before_del = sc[9]
        f_c.unlink()
        sd_err, _ = w_compile(w, "del_err", srcs3, [f"{rel}/gen.srcjar"], expect_ok=False)
        assert sd_err[9] < bytes_before_del, (bytes_before_del, sd_err)
        sd, _ = w_compile(w, "del_ok", srcs, [f"{rel}/gen.srcjar"])
        assert (sd[6] - sd_err[6], sd[7] - sd_err[7]) == (3, 0), (sd_err, sd)

        # (e) In-place mutation: sub-ms mtime_ns, same-mtime inode swap, size change.
        t1 = b'package p; public class A { public static final String V = "M001"; }\n'
        f_a.write_bytes(t1)
        st0 = f_a.stat()
        se0, _ = w_compile(w, "mut0", srcs, [f"{rel}/gen.srcjar"])

        t2 = b'package p; public class A { public static final String V = "M002"; }\n'
        assert len(t2) == st0.st_size
        with open(f_a, "r+b") as f:
            f.write(t2)
        os.utime(f_a, ns=(st0.st_atime_ns, st0.st_mtime_ns + 123456))
        se1, _ = w_compile(w, "mut_ns", srcs, [f"{rel}/gen.srcjar"])
        assert se1[7] == se0[7] + 1 and se1[9] == se0[9], (se0, se1)

        st1 = f_a.stat()
        t3 = b'package p; public class A { public static final String V = "M003"; }\n'
        assert len(t3) == st1.st_size
        tmp_a = ast_dir / "A.java.tmp"
        tmp_a.write_bytes(t3)
        os.utime(tmp_a, ns=(st1.st_atime_ns, st1.st_mtime_ns))
        os.replace(tmp_a, f_a)
        assert f_a.stat().st_ino != st1.st_ino
        se2, _ = w_compile(w, "mut_ino", srcs, [f"{rel}/gen.srcjar"])
        assert se2[7] == se1[7] + 1 and se2[9] == se1[9], (se1, se2)

        f_a.write_text('package p; public class A { public static final String V = "M004_LONGER"; }\n')
        se3, _ = w_compile(w, "mut_sz", srcs, [f"{rel}/gen.srcjar"])
        assert se3[7] == se2[7] + 1, (se2, se3)

        # (f) Syntax error + recovery (no cache poison; unchanged files keep hitting).
        f_a.write_text('package p; public class A { @@@ BROKEN\n')
        sf_err, diag = w_compile(w, "syn_err", srcs, [f"{rel}/gen.srcjar"], expect_ok=False)
        assert sf_err[7] == se3[7] + 1, (se3, sf_err)
        assert sf_err[9] < se3[9], (se3, sf_err)
        f_a.write_text('package p; public class A { public static final String V = "M005"; }\n')
        sf_ok, _ = w_compile(w, "syn_ok", srcs, [f"{rel}/gen.srcjar"])
        assert (sf_ok[6] - sf_err[6], sf_ok[7] - sf_err[7]) == (2, 1), (sf_err, sf_ok)

        # Binding (compile) error (valid syntax, missing symbol) + recovery.
        f_a.write_text('package p; public class A extends MissingBase { }\n')
        sb_err, bdiag = w_compile(w, "bind_err", srcs, [f"{rel}/gen.srcjar"], expect_ok=False)
        assert b"MissingBase" in bdiag and sb_err[6] - sf_ok[6] == 2 and sb_err[7] == sf_ok[7] + 1, sb_err
        f_a.write_text('package p; public class A { public static final String V = "M006"; }\n')
        sb_ok, _ = w_compile(w, "bind_ok", srcs, [f"{rel}/gen.srcjar"])
        assert (sb_ok[6] - sb_err[6], sb_ok[7] - sb_err[7]) == (2, 1), (sb_err, sb_ok)

        # (i) Relative path alias isolation (SourceFile.path() in manifest proto must match CLI string).
        alias_srcs = [f"./{rel}/A.java", f"{rel}/B.java"]
        w_compile(w, "alias", alias_srcs, [f"{rel}/gen.srcjar"], manifest=True)

        # (h) LRU eviction under --ast-cache-max-mb 1 (estimate ~2x UTF-8 -> >300 KB each evicts).
        pad = "// " + ("x" * 320_000) + "\n"
        big_srcs = []
        for idx in range(3):
            bf = ast_dir / f"Big{idx}.java"
            bf.write_text(f"package p;\n{pad}public class Big{idx} {{ public static final int N = {idx}; }}\n")
            big_srcs.append(f"{rel}/Big{idx}.java")
        sb_ev, _ = w_compile(w, "lru", big_srcs)
        assert sb_ev[8] > sb_ok[8] and sb_ev[9] <= (1 << 20), (sb_ok, sb_ev)
        # Re-compile Big2 (still hot) -> hit.
        sb_hot, _ = w_compile(w, "lru_hot", [big_srcs[2]])
        assert sb_hot[6] == sb_ev[6] + 1 and sb_hot[7] == sb_ev[7], (sb_ev, sb_hot)
    finally:
        w.close()
    print(f"PASS: ast-{label}")

run_suite(
    "jvm",
    [f"{jdk}/bin/java", "-cp", f"{worker_jar}:{turbine}", "McjNosTurbineWorker"],
    allowed_jars={worker_jar, turbine},
)
run_ast_suite(
    "jvm",
    [f"{jdk}/bin/java", "-cp", f"{worker_jar}:{turbine}", "McjNosTurbineWorker"],
    allowed_jars={worker_jar, turbine},
)

if aot_bin:
    run_suite("aot", [aot_bin], allowed_jars=set())
    run_ast_suite("aot", [aot_bin], allowed_jars=set())
else:
    print("SKIP: AOT worker suite (MCJ / TURBINE_WORKER_BIN not provided)")

if aot_bin and nos:
    print("=== Running live mcj-nos pool --exec suite ===")
    state = root / "pool_state"
    state.mkdir(mode=0o700)
    env = {"PATH": "/usr/bin:/bin", "JAVA_HOME": jdk}
    subprocess.run(
        [nos, "pool", "start", str(state),
         "--exec", aot_bin,
         "--exec-arg", "--warm-release", "--exec-arg", "17",
         "--exec-arg", "--cache-stats",
         "-W", "1", "--daemon"],
        check=True, env=env,
    )
    try:
        clear_app_outs()
        r1 = subprocess.run(
            [nos, "pool", "run", str(state), "--cwd", str(cwd), "--", "@app.params"],
            capture_output=True, check=True, env=env,
        )
        clear_app_outs()
        r2 = subprocess.run(
            [nos, "pool", "run", str(state), "--cwd", str(cwd), "--", "@app.params"],
            capture_output=True, check=True, env=env,
        )
        assert sha(cwd / "out/app.jar") == sha(ref_dir / "app.jar")
        s1, _ = parse_stats(r1.stderr)
        s2, _ = parse_stats(r2.stderr)
        assert s1[0] == 0 and s1[1] == 2 and s1[4] == 1 and s1[5] == 1, s1
        assert s2[0] == 2 and s2[1] == 2 and s2[4] == 2 and s2[5] == 1, s2
        st = subprocess.run([nos, "pool", "--status", str(state)], capture_output=True, check=True, env=env)
        assert st.returncode == 0
    finally:
        subprocess.run([nos, "pool", "--shutdown", str(state)], check=False, env=env)
    after = subprocess.run([nos, "pool", "--status", str(state)], capture_output=True, env=env)
    assert after.returncode != 0, f"pool still running after shutdown: {after.stdout!r}"
    # Also verify live mcj-nos pool --exec with --cache-asts.
    state_ast = root / "pool_state_ast"
    state_ast.mkdir(mode=0o700)
    subprocess.run(
        [nos, "pool", "start", str(state_ast),
         "--exec", aot_bin,
         "--exec-arg", "--warm-release", "--exec-arg", "17",
         "--exec-arg", "--cache-asts",
         "--exec-arg", "--cache-stats",
         "-W", "1", "--daemon"],
        check=True, env=env,
    )
    try:
        clear_app_outs()
        ra1 = subprocess.run(
            [nos, "pool", "run", str(state_ast), "--cwd", str(cwd), "--", "@app.params"],
            capture_output=True, check=True, env=env,
        )
        clear_app_outs()
        ra2 = subprocess.run(
            [nos, "pool", "run", str(state_ast), "--cwd", str(cwd), "--", "@app.params"],
            capture_output=True, check=True, env=env,
        )
        assert sha(cwd / "out/app.jar") == sha(ref_dir / "app.jar")
        sa1, _ = parse_ast_stats(ra1.stderr)
        sa2, _ = parse_ast_stats(ra2.stderr)
        assert sa1[6] == 0 and sa1[7] == 2, sa1
        assert sa2[6] == 2 and sa2[7] == 2, sa2
    finally:
        subprocess.run([nos, "pool", "--shutdown", str(state_ast)], check=False, env=env)
    after_ast = subprocess.run([nos, "pool", "--status", str(state_ast)], capture_output=True, env=env)
    assert after_ast.returncode != 0, f"ast pool still running after shutdown: {after_ast.stdout!r}"
    print("PASS: mcj-nos pool --exec")
else:
    print("SKIP: mcj-nos pool --exec suite (NOS with --exec not available)")

print("ALL TURBINE POOL TESTS PASSED")
PY
