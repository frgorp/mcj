#!/usr/bin/env bash
# Linux x86-64, static glibc and Python 3. No JDK needed.
set -euo pipefail
ulimit -c 0
umask 077
here=$(cd "$(dirname "$0")" && pwd)
nos=$(realpath "${NOS:-$here/../../build/mcj-nos}")
t=$(mktemp -d "${TMPDIR:-/tmp}/pool.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
cd "$t"
cc -Wall -Werror -static -O2 -o worker "$here/pool_worker.c"
env -i PATH=/usr/bin:/bin HOME="$PWD" "$nos" checkpoint image --wait-stdin ready -- ./worker

env -i PATH=/usr/bin:/bin HOME="$PWD" python3 - "$nos" <<'PY'
import ctypes, os, signal, struct, subprocess, sys, threading, time
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from pathlib import Path

pool = [sys.argv[1], 'pool']
image = Path.cwd() / 'image'
control = image / '.pool'
sock = control / 'control.sock'
pidfile = control / 'pid'
ledger = Path('workers')


def client(command, *args, data=b'', cwd=None, target=None):
    return subprocess.run([*pool, command, target or image, *args], input=data,
                          cwd=cwd, capture_output=True, timeout=10)


def status(*args, **expected):
    deadline = time.monotonic() + 8
    while True:
        result = client('--status', *args)
        if not result.returncode:
            fields = dict(item.split('=') for item in result.stdout.decode().split())
            stats = {key: int(value) for key, value in fields.items()}
            if all(stats[k] == v for k, v in expected.items()):
                assert stats['rss_kib'] >= 0 and stats['uptime_s'] >= 0, stats
                return stats
        assert time.monotonic() < deadline, (expected, result)
        time.sleep(.02)


@contextmanager
def server(*args):
    ledger.write_text('')
    proc = subprocess.Popen([*pool, 'start', image, *args], start_new_session=True)
    try:
        status(pid=proc.pid, workers=0, active=0, idle=0, jobs=0, queued=0, threads=1)
        assert int(pidfile.read_text()) == proc.pid
        assert control.stat().st_mode & 0o777 == 0o700
        assert sock.is_socket() and sock.stat().st_mode & 0o777 == 0o600
        yield proc
        assert proc.wait(timeout=10) == 0
        assert not pidfile.exists() and not sock.exists()
        pids = ledger.read_text().splitlines()
        assert pids and all(not Path('/proc', p).exists() for p in pids), pids
    finally:
        # The entire test server is in a private session. Clean up on failures too.
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        proc.wait()


def field(value):
    raw = os.fsencode(value)
    return struct.pack('!I', len(raw)) + raw


def job(tag, data=b'', fail=False, *, options=(), run_from=None):
    cwd = Path.cwd() / ('job ' + tag)
    cwd.mkdir()
    env = ['TAG=' + tag + ' = test', 'EMPTY=']
    result = client('run', *options, '--cwd', cwd, '--env', env[0], '--env', env[1],
                    data=data, cwd=run_from)
    assert result.returncode == (23 if fail else 0), result
    assert result.stderr == (b'\0stderr\xff\n\0' if fail else b''), result.stderr
    assert result.stdout[4:] == field(cwd) + struct.pack('!I', 2) + b''.join(map(field, env)) + data, tag
    return struct.unpack('!I', result.stdout[:4])[0]


with server('-W', '1', '--max-jobs', '2'):
    first = job('A')
    status(max_workers=1, workers=1, active=0, idle=1, jobs=1, queued=0, threads=2)
    # More than a pipe buffer, with every byte value and no trailing newline.
    assert job('B', bytes(range(256)) * 1024, fail=True) == first
    second = job('C')
    assert first != second
    status(jobs=3)
    crash = client('run', data=b'crash')
    assert crash.returncode > 0 and crash.stderr, crash
    assert job('D') != second
    client('--shutdown').check_returncode()

# A barrier makes saturation observable even on very fast hosts. Shut down
# with work both running and queued; every accepted job must still complete.
with server('--workers', '2', '--max-jobs', '2'):
    with ThreadPoolExecutor(9) as clients:
        burst = [clients.submit(job, str(i), b'hold' + bytes([i])) for i in range(8)]
        try:
            status(max_workers=2, workers=2, active=2, idle=0, queued=6, threads=3)
            drain = clients.submit(client, '--shutdown')
            time.sleep(.1)
            assert not drain.done(), 'shutdown returned with work outstanding'
        finally:
            Path('release').touch()
        pids = [future.result() for future in burst]
        # One worker can finish both jobs before its peer finishes booting.
        # Verify the per-PID cap, not a particular scheduling order.
        assert len(set(pids)) >= 4 and all(pids.count(p) <= 2 for p in pids), pids
        drain.result().check_returncode()

with server('-W', '1', '--job-timeout', '1'):
    Path('release').unlink()
    timed = client('run', data=b'hold')
    assert timed.returncode == 125 and b'timed out' in timed.stderr, timed
    duplicate = client('start')
    assert duplicate.returncode != 0, duplicate
    job('timeout recovered')
    client('--shutdown').check_returncode()

for sig in (signal.SIGINT, signal.SIGTERM):
    with server('-W', '1') as proc:
        job(sig.name)
        with ThreadPoolExecutor(2) as clients:
            blocked = clients.submit(client, 'run', data=b'hold')
            status(active=1, threads=2)
            drain = clients.submit(client, '--shutdown')
            deadline = time.monotonic() + 5
            while client('--status').returncode == 0:
                assert time.monotonic() < deadline
            proc.send_signal(sig)
            assert blocked.result().returncode != 0
            assert drain.result().returncode == 125

with server('--idle-timeout', '1'):
    job('idle')
    status(idle=1, jobs=1)

# Adopt detached servers so we can wait for their exact exit status (even
# under a PID 1 that doesn't reap) and clean up if an assertion fails.
PR_SET_CHILD_SUBREAPER = 36
assert ctypes.CDLL(None).prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) == 0


def wait_server(pid, workers=(), expected=0):
    deadline = time.monotonic() + 8
    while True:
        done, code = os.waitpid(pid, os.WNOHANG)
        if done:
            assert os.waitstatus_to_exitcode(code) == expected, (pid, code)
            break
        assert time.monotonic() < deadline, f'server {pid} did not stop'
        time.sleep(.02)
    for p in (pid, *workers):
        assert not Path(f'/proc/{p}').exists(), f'leaked PID {p}'


@contextmanager
def detached():
    children = Path('/proc/thread-self/children')
    try:
        yield
        assert not children.read_text().strip(), f'unexpected children: {children.read_text()}'
    finally:
        # All client threads have joined. Only kill our own unreaped children,
        # including any workers subsequently reparented on supervisor exit.
        while True:
            pids = children.read_text().split()
            if not pids:
                break
            for p in map(int, pids):
                os.kill(p, signal.SIGKILL)
                os.waitpid(p, 0)


with detached():
    # Kill an empty server so both custom endpoint files remain, then
    # restart it. The daemon parent must only return success once ready.
    base = Path.cwd() / 'custom'
    base.mkdir()
    custom = base / 'test.sock'
    custom_pid = base / 'test.sock.pid'
    opts = ('--socket', custom)
    # A private regular file is not a socket or an orphaned PID file.
    for unrelated in (custom, custom_pid):
        unrelated.write_text('keep me')
        assert client('start', '--daemon', *opts).returncode != 0
        assert unrelated.read_text() == 'keep me'
        unrelated.unlink()
    client('start', '--daemon', *opts).check_returncode()
    pid = int(custom_pid.read_text())
    client('--status', *opts).check_returncode()
    status(*opts, pid=pid, workers=0, threads=1)
    assert os.getsid(pid) == pid
    os.kill(pid, signal.SIGKILL)
    wait_server(pid, expected=-signal.SIGKILL)
    assert custom.is_socket() and int(custom_pid.read_text()) == pid
    client('start', '--daemon', '--inherit-cwd', *opts, cwd=base).check_returncode()
    restarted = int(custom_pid.read_text())
    assert restarted != pid
    duplicate = client('start', '--daemon', *opts)
    assert duplicate.returncode != 0 and duplicate.stderr, duplicate
    worker = job('restarted', options=opts)
    # Distinguish the inherited server cwd from both the checkpoint cwd
    # and the job's --cwd (which is just metadata in this fixture).
    assert (base / 'workers').read_text() == f'{worker}\n'
    status(*opts, pid=restarted, jobs=1, idle=1, threads=2)
    client('--shutdown', *opts).check_returncode()
    wait_server(restarted, [worker])
    assert not custom.exists() and not custom_pid.exists()
    client('--shutdown', *opts).check_returncode()

# No image is needed for an already-framed tool. Exercise the same server,
# including binary payloads, worker recycling, timeout and cold-client races.
checkpoint = image
image = Path.cwd() / 'direct'
image.mkdir(mode=0o700)
script = image / 'worker.py'
script.write_text(r"""
import os, signal, struct, sys
assert sys.argv[1:] == ['--marker', 'two words']
stdin, stdout = sys.stdin.buffer, sys.stdout.buffer
while True:
    size = stdin.read(4)
    if not size: break
    body = stdin.read(struct.unpack('!I', size)[0])
    if body.endswith(b'crash'): os._exit(10)
    if body.endswith(b'hold'): signal.pause()
    stdout.write(struct.pack('!IIII', 12 + len(body), 0, 4 + len(body), os.getpid()) + body)
    stdout.flush()
""")
options = ('--exec', sys.executable, '--exec-arg', script, '--exec-arg', '--marker',
           '--exec-arg', 'two words', '--inherit-cwd', '-W', '1', '--max-jobs', '2')
assert client('start', '--exec-arg', 'missing').returncode != 0
assert client('start', '--daemon', '--exec', script).returncode != 0
assert client('start', '--daemon', '--key-file', 'key', *options).returncode != 0
with detached():
    client('start', '--daemon', '--job-timeout', '1', *options).check_returncode()
    pid = status(workers=0, threads=1)['pid']
    first = job('direct', b'direct\0bytes')
    assert job('reuse') == first
    second = job('recycled')
    assert first != second
    assert client('run', data=b'crash').returncode == 125
    third = job('recovery')
    assert third != second
    timed = client('run', data=b'hold')
    assert timed.returncode == 125 and b'timed out' in timed.stderr, timed
    client('--shutdown').check_returncode()
    wait_server(pid, [first, second, third])
lock = image / 'lock'
lock.symlink_to(script)
assert client('run', '--autostart', *options, data=b'bad lock').returncode != 0
lock.unlink()
with detached():
    with ThreadPoolExecutor(8) as clients:
        jobs = [clients.submit(job, f'direct{i}', b'job', options=('--autostart', '--idle-timeout', '1', *options))
                for i in range(8)]
        workers = {f.result() for f in jobs}
    assert len(workers) == 4
    pid = status(jobs=8, max_workers=1)['pid']
    assert lock.is_file() and lock.stat().st_mode & 0o777 == 0o600
    assert not (image / 'meta.bin').exists()
    wait_server(pid, workers)
    client('--shutdown').check_returncode()

# A scrubbed build and an interactive shell must find the same deep endpoint
# regardless of which side created it. Canonicalize aliases of its ancestors.
deep = Path.cwd() / ('long-' * 24)
deep.mkdir()
image = checkpoint.rename(deep / 'image')
runtime = Path.cwd() / 'runtime'
runtime.mkdir(mode=0o700)
alias = Path.cwd() / ('alias-' * 20)
alias.symlink_to(deep)
h = 14695981039346656037
for c in bytes(image.resolve()):
    h = ((h ^ c) * 1099511628211) & ((1 << 64) - 1)
fallback = Path(f'/tmp/mcj-nos-{os.getuid()}') / str(h)
endpoint = fallback / 'control.sock'
try:
    for with_xdg in (False, True):
        with detached():
            if with_xdg: os.environ['XDG_RUNTIME_DIR'] = str(runtime)
            else: os.environ.pop('XDG_RUNTIME_DIR', None)
            worker = job(f'deep-{with_xdg}', options=('--autostart',))
            if with_xdg: del os.environ['XDG_RUNTIME_DIR']
            else: os.environ['XDG_RUNTIME_DIR'] = str(runtime)
            assert endpoint.is_socket() and endpoint.stat().st_mode & 0o777 == 0o600
            client('--status', target=alias / 'image').check_returncode()
            pid = status(jobs=1, idle=1, threads=2)['pid']
            assert int((fallback / 'pid').read_text()) == pid
            client('--shutdown').check_returncode()
            wait_server(pid, [worker])
            assert not endpoint.exists() and not (fallback / 'pid').exists()
            client('--shutdown').check_returncode()
finally:
    if fallback.exists(): fallback.rmdir()

base = Path.cwd() / 'autostart'
base.mkdir()
barrier = threading.Barrier(16, timeout=8)


def cold(i):
    barrier.wait()
    options = ('--autostart', '-W', '3', '--idle-timeout', '1', '--inherit-cwd')
    return job(f'cold {i}', b'hold' + bytes([i]), options=options, run_from=base)


try:
    with detached():
        with ThreadPoolExecutor(16) as clients:
            burst = [clients.submit(cold, i) for i in range(16)]
            try:
                pid = status(max_workers=3, active=3, queued=13, threads=4)['pid']
                assert (fallback / 'control.sock').is_socket()
                assert int((fallback / 'pid').read_text()) == pid
                for directory in (fallback.parent, fallback):
                    assert directory.stat().st_uid == os.getuid()
                    assert directory.stat().st_mode & 0o777 == 0o700
            finally:
                (base / 'release').touch()
            workers = {f.result() for f in burst}
        assert len(workers) == 3 and workers == set(map(int, (base / 'workers').read_text().split()))
        status(pid=pid, jobs=16, idle=3, threads=4)
        wait_server(pid, workers)  # No explicit shutdown: exercise idle expiry.
        assert not (fallback / 'control.sock').exists() and not (fallback / 'pid').exists()
        client('--shutdown').check_returncode()
finally:
    if fallback.exists():
        fallback.rmdir()

print('mcj-nos pool PASS')
PY
