#!/usr/bin/env python3
"""Compare stateless restores and a pool across overlapping javac classpaths."""
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
from pathlib import Path
import os, resource, struct, subprocess, tempfile, threading, time, zipfile

ROOT = Path(__file__).resolve().parents[2]
NOS = Path(os.environ.get('NOS', ROOT / 'build/mcj-nos')).resolve()
JDK = Path(os.environ.get('JAVA_HOME', Path.home() / '.cache/mulingo-toolchain/jdk-17'))
FLAGS = ['-XX:-UsePerfData', '-XX:+DisableAttachMechanism', '-XX:+UseParallelGC',
         '-XX:ParallelGCThreads=2', '-XX:CICompilerCount=2', '-Xms32m', '-Xmx256m']
W, COUNT = 8, 240
CLASSPATHS = ("AB", "BC", "AC")


def frame(data):
    return struct.pack('!I', len(data)) + data


def cpu():
    r = resource.getrusage(resource.RUSAGE_CHILDREN)
    return r.ru_utime + r.ru_stime


def benchmark(directory, pooled):
    mode = 'pool' if pooled else 'restore'
    processes, seen = set(), set()
    lock = threading.Lock()
    stopped = threading.Event()
    peak_kib = 0
    server = None
    pool = [NOS, 'pool']
    start_cpu = cpu()
    print(mode, 'load avg', os.getloadavg(), flush=True)
    begin = time.monotonic()
    if pooled:
        server = subprocess.Popen([*pool, 'start', 'image', '-W', str(W), '--idle-timeout', '2'])

    def sample():
        nonlocal peak_kib
        while not stopped.is_set():
            with lock:
                pids = processes.copy()
            if server:
                pids.add(server.pid)
                children = Path(f'/proc/{server.pid}/task/{server.pid}/children')
                try:
                    pids.update(map(int, children.read_text().split()))
                except (FileNotFoundError, ProcessLookupError):
                    pass
            seen.update(pids)
            kib = 0
            for pid in pids:
                try:
                    pages = Path(f'/proc/{pid}/statm').read_text().split()
                    if len(pages) >= 2:
                        kib += int(pages[1]) * os.sysconf('SC_PAGE_SIZE') // 1024
                except (FileNotFoundError, ProcessLookupError):
                    pass
            peak_kib = max(peak_kib, kib)
            stopped.wait(.025)

    def compile_one(i):
        cwd = directory / f'job{i}'
        deps = CLASSPATHS[i % len(CLASSPATHS)]
        cp = os.pathsep.join(f'../{name}.jar' for name in deps)
        argv = ['--release', '17', '-proc:none', '-encoding', 'UTF-8',
                '-cp', cp, '-d', mode, f'Job{i}.java']
        if pooled:
            cmd = [*pool, 'run', 'image', '--cwd', cwd, '--', *argv]
            data = b''
        else:
            cmd = [NOS, 'restore', 'image']
            data = frame(frame(bytes(cwd)) + bytes(4) + b'\0'.join(map(str.encode, argv)) + b'\0')
        with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as p:
            with lock:
                processes.add(p.pid)
            try:
                stdout, stderr = p.communicate(data, timeout=45)
            except subprocess.TimeoutExpired:
                p.kill()
                raise
            finally:
                with lock:
                    processes.remove(p.pid)
            assert p.returncode == 0 and not stderr, (i, p.returncode, stderr[:500])
            if not pooled:
                assert stdout == frame(bytes(8)), (i, stdout[:500])
            else:
                assert not stdout, (i, stdout[:500])
        return sha256((cwd / mode / f'Job{i}.class').read_bytes()).digest()

    sampler = threading.Thread(target=sample)
    sampler.start()
    try:
        if server:
            while subprocess.run([*pool, '--status', 'image'], capture_output=True).returncode:
                assert server.poll() is None and time.monotonic() - begin < 10
                time.sleep(.01)
        with ThreadPoolExecutor(W) as jobs:
            hashes = list(jobs.map(compile_one, range(COUNT)))
        wall = time.monotonic() - begin
        if server:
            print(subprocess.check_output([*pool, '--status', 'image']).decode().strip())
            assert server.wait(timeout=10) == 0
    finally:
        stopped.set()
        sampler.join()
        if server and server.poll() is None:
            server.terminate()
            try:
                server.wait(timeout=10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
                raise
    leaked = [pid for pid in seen if Path(f'/proc/{pid}').exists()]
    assert not leaked, leaked
    print(f'{mode}: n={COUNT}, W={W}, wall={wall:.3f}s, CPU={cpu()-start_cpu:.3f}s, '
          f'peak_RSS={peak_kib} KiB, leaked={len(leaked)}, digest={sha256(b"".join(hashes)).hexdigest()}',
          flush=True)
    return wall, hashes


with tempfile.TemporaryDirectory(prefix='nos-fanout-') as t:
    directory = Path(t).resolve()
    os.chdir(directory)
    env = {'HOME': t, 'PATH': '/usr/bin:/bin'}
    for n, name in enumerate('ABC'):
        Path(name + '.java').write_text(f'package lib; public class {name} '
                                       f'{{public static int f(int x){{return x*{n+2};}}}}')
    subprocess.run([JDK/'bin/javac', *['-J'+f for f in FLAGS], '--release', '17', '-d', 'worker',
                    ROOT/'runner/McjNosToolWorker.java', 'A.java', 'B.java', 'C.java'], env=env, check=True)
    for name in 'ABC':
        cls = Path(f'worker/lib/{name}.class')
        with zipfile.ZipFile(f'{name}.jar', 'w', compression=zipfile.ZIP_DEFLATED) as jar:
            jar.write(cls, f'lib/{name}.class')
        cls.unlink()
    for i in range(COUNT):
        d = Path(f'job{i}')
        d.mkdir()
        a, b = CLASSPATHS[i % len(CLASSPATHS)]
        (d/f'Job{i}.java').write_text(f'''import java.util.List;
public class Job{i} {{
    public static int sum(List<Integer> values) {{
        int result = {i};
        for (int v : values) result += lib.{a}.f(v) + lib.{b}.f(v);
        return result;
    }}
}}''')
    subprocess.run([NOS, 'checkpoint', 'image', '--wait-stdin', 'ready', '--',
                    JDK/'bin/java', *FLAGS, '-cp', str(directory/'worker'),
                    'McjNosToolWorker', 'ready', '--cache-jars'], env=env, check=True)
    before, expected = benchmark(directory, False)
    after, actual = benchmark(directory, True)
    assert expected == actual
    print(f'{len(expected)} byte-identical outputs, speedup={before/after:.2f}x')
