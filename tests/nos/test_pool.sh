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
    if body.endswith(b'exit42'): os._exit(42)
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
    # Direct --exec worker exiting 42 before its first reply is still a worker crash (125).
    assert client('run', data=b'exit42').returncode == 125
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

# Two direct pools can share a private directory, but only one server can
# own a given socket. Keep the same lock inode on clean and crash restarts.
shared = Path.cwd() / 'shared'
shared.mkdir(mode=0o700)
a, b = (shared / name for name in ('a.sock', 'b.sock'))
a_lock, b_lock = (Path(str(path) + '.lock') for path in (a, b))

def start_direct(path):
    return client('start', '--daemon', '--socket', path, *options)

with detached():
    a_lock.symlink_to(script)
    assert start_direct(a).returncode != 0 and a_lock.is_symlink()
    a_lock.unlink()
    a_lock.write_text('unrelated')
    assert start_direct(a).returncode != 0 and a_lock.read_text() == 'unrelated'
    a_lock.unlink()
    a_lock.touch(mode=0o600)
    os.link(a_lock, shared / 'alias')
    assert start_direct(a).returncode != 0 and not a.exists()
    (shared / 'alias').unlink()
    a_lock.chmod(0o644)
    assert start_direct(a).returncode != 0 and not a.exists()
    a_lock.unlink()
    with ThreadPoolExecutor(2) as clients:
        for result in clients.map(start_direct, (a, b)):
            result.check_returncode()
    apid = status('--socket', a)['pid']
    bpid = status('--socket', b)['pid']
    assert apid != bpid
    for path, lock_path, pid in ((a, a_lock, apid), (b, b_lock, bpid)):
        assert path.is_socket() and int(Path(str(path) + '.pid').read_text()) == pid
        assert lock_path.is_file() and lock_path.stat().st_mode & 0o777 == 0o600
    inodes = (a_lock.stat().st_ino, b_lock.stat().st_ino)
    assert inodes[0] != inodes[1]
    duplicate = start_direct(a)
    assert duplicate.returncode != 0 and b'pool socket in use' in duplicate.stderr, duplicate
    aw = job('a', options=('--socket', a))
    bw = job('b', options=('--socket', b))
    assert aw != bw
    client('--shutdown', '--socket', a).check_returncode()
    wait_server(apid, [aw])
    assert not a.exists() and not (shared / 'a.sock.pid').exists()
    assert job('b-still-live', options=('--socket', b)) == bw
    status('--socket', b, pid=bpid, jobs=2)
    with ThreadPoolExecutor(2) as clients:
        starts = list(clients.map(start_direct, (a, a)))
    assert sum(s.returncode == 0 for s in starts) == 1, starts
    apid = status('--socket', a)['pid']
    os.kill(apid, signal.SIGKILL)
    wait_server(apid, expected=-signal.SIGKILL)
    assert a.is_socket() and a_lock.is_file()
    aw = job('a-autostart', options=('--autostart', '--socket', a, *options))
    apid = status('--socket', a, jobs=1)['pid']
    client('--shutdown', '--socket', b).check_returncode()
    wait_server(bpid, [bw])
    assert not b.exists() and not (shared / 'b.sock.pid').exists()
    assert job('a-still-live', options=('--socket', a)) == aw
    client('--shutdown', '--socket', a).check_returncode()
    wait_server(apid, [aw])
    assert (a_lock.stat().st_ino, b_lock.stat().st_ino) == inodes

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
    if fallback.exists():
        (fallback / 'control.sock.lock').unlink(missing_ok=True)
        fallback.rmdir()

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
        (fallback / 'control.sock.lock').unlink(missing_ok=True)
        fallback.rmdir()

# FR-45: Propagate stale-image exit code 42 and exact backing-file path through
# mcj-nos pool (start, daemon, --autostart) without leaking PIDs or retrying forever,
# while keeping restored-worker exits of 42 (without mcj-nos: restore error) at 125.
import shutil

def drain_detached():
    children = Path('/proc/thread-self/children')
    deadline = time.monotonic() + 8
    while True:
        pids = children.read_text().split()
        if not pids:
            return
        for p in map(int, pids):
            try:
                done, code = os.waitpid(p, os.WNOHANG)
                if done:
                    assert os.waitstatus_to_exitcode(code) == 0, (p, code)
            except ChildProcessError:
                pass
        assert time.monotonic() < deadline, f'leaked children: {children.read_text()}'
        time.sleep(.02)

fr45 = Path.cwd() / 'fr45'
fr45.mkdir(mode=0o700)
orig_worker = Path.cwd() / 'worker'

def make_stale_case(name):
    d = fr45 / name
    d.mkdir(mode=0o700)
    w = d / 'worker'
    shutil.copy2(orig_worker, w)
    im = d / 'image'
    subprocess.run([sys.argv[1], 'checkpoint', im, '--wait-stdin', 'ready', '--', './worker'],
                   cwd=d, check=True, capture_output=True)
    return d, w, im

# 1. Foreground pool start + backing-file mtime change -> rc=42 + exact path, server exits 0.
d1, w1, im1 = make_stale_case('mtime')
with detached():
    proc = subprocess.Popen([*pool, 'start', im1, '-W', '1'], start_new_session=True,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    deadline = time.monotonic() + 8
    while client('--status', target=im1).returncode != 0:
        assert time.monotonic() < deadline
        time.sleep(.02)
    os.utime(w1, (1234, 1234))
    res = client('run', target=im1, data=b'hello')
    assert res.returncode == 42, res
    err = res.stderr.decode('utf-8', 'replace')
    assert f'mcj-nos: stale backing file: {w1} (' in err and 'mtime' in err, err
    assert proc.wait(timeout=10) == 0
    assert not (im1 / '.pool' / 'control.sock').exists()
    assert not (im1 / '.pool' / 'pid').exists()
    drain_detached()

# 2. Daemon pool start + respawn after --max-jobs + size change + pre-connected callers
# -> all connected callers get rc=42 + exact path (no retry storm), daemon exits 0 cleanly.
import socket
d2, w2, im2 = make_stale_case('size')
with detached():
    client('start', '--daemon', '-W', '1', '--max-jobs', '1', target=im2).check_returncode()
    pid2 = int((im2 / '.pool' / 'pid').read_text())
    # Run one healthy job so worker 1 recycles; next job must respawn via mcj-nos restore.
    ok_res = client('run', target=im2, data=b'warm')
    assert ok_res.returncode == 0, ok_res
    deadline = time.monotonic() + 8
    while True:
        st = client('--status', target=im2)
        if st.returncode == 0 and b'workers=0 ' in st.stdout:
            break
        assert time.monotonic() < deadline, st
        time.sleep(.02)
    # Pre-connect 4 clients before modifying w2 so all 4 are guaranteed accepted before drain.
    socks = []
    sock2 = im2 / '.pool' / 'control.sock'
    for _ in range(4):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.connect(str(sock2))
        socks.append(s)
    with open(w2, 'ab') as f:
        f.write(b'\x00')
    body = field(d2) + struct.pack('!I', 0) + b'hi'
    req = b'R' + field(body)
    for s in socks:
        s.sendall(req)
    for s in socks:
        hdr = b''
        while len(hdr) < 4:
            chunk = s.recv(4 - len(hdr))
            assert chunk, 'unexpected EOF waiting for stale reply'
            hdr += chunk
        total = struct.unpack('!I', hdr)[0]
        buf = b''
        while len(buf) < total:
            chunk = s.recv(total - len(buf))
            assert chunk, 'truncated stale reply'
            buf += chunk
        s.close()
        code, out_len = struct.unpack('!II', buf[:8])
        err = buf[8 + out_len:].decode('utf-8', 'replace')
        assert code == 42, (code, err)
        assert f'mcj-nos: stale backing file: {w2} (' in err and 'size' in err, err
    wait_server(pid2)
    assert not sock2.exists()
    assert not (im2 / '.pool' / 'pid').exists()

# 2b. In-flight healthy worker finishes its job when a second worker fails stale with 42.
d2b, w2b, im2b = make_stale_case('inflight')
with detached():
    client('start', '--daemon', '-W', '2', target=im2b).check_returncode()
    pid2b = int((im2b / '.pool' / 'pid').read_text())
    with ThreadPoolExecutor(2) as clients:
        held = clients.submit(client, 'run', target=im2b, data=b'hold')
        # Wait until worker 1 has actually restored and entered its hold loop.
        deadline = time.monotonic() + 8
        while not (d2b / 'workers').exists() or not (d2b / 'workers').read_text().strip():
            assert time.monotonic() < deadline
            time.sleep(.02)
        os.utime(w2b, (2345, 2345))
        stale_res = client('run', target=im2b, data=b'second')
        assert stale_res.returncode == 42, stale_res
        err = stale_res.stderr.decode('utf-8', 'replace')
        assert f'mcj-nos: stale backing file: {w2b} (' in err and 'mtime' in err, err
        (d2b / 'release').touch()
        assert held.result().returncode == 0, held.result()
    wait_server(pid2b)

# 3. --autostart + inode replacement + concurrent callers -> all rc=42 + exact path, 0 leaks.
d3, w3, im3 = make_stale_case('inode')
with detached():
    w3_new = d3 / 'worker.new'
    shutil.copy2(w3, w3_new)
    os.replace(w3_new, w3)
    with ThreadPoolExecutor(4) as clients:
        results = [f.result() for f in [clients.submit(client, 'run', '--autostart', '-W', '2', target=im3, data=b'hi')
                                        for _ in range(4)]]
    for res in results:
        assert res.returncode == 42, res
        err = res.stderr.decode('utf-8', 'replace')
        assert f'mcj-nos: stale backing file: {w3} (' in err and 'inode' in err, err
    drain_detached()
    assert not (im3 / '.pool' / 'control.sock').exists()
    assert not (im3 / '.pool' / 'pid').exists()

# 4. Restored worker calling _exit(42) (without mcj-nos: restore error) stays rc=125.
d4 = fr45 / 'app42'
d4.mkdir(mode=0o700)
(d4 / 'w42.c').write_text(r"""
#include <arpa/inet.h>
#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int main(void) {
    assert(!close(open("ready", O_WRONLY | O_EXCL | O_CREAT, 0600)));
    uint32_t n;
    while (fread(&n, 4, 1, stdin) == 1) {
        n = ntohl(n);
        char *b = malloc(n);
        assert(b && fread(b, 1, n, stdin) == n);
        if (n >= 6 && !memcmp(b + n - 6, "exit42", 6)) {
            const char msg[] = "app warning: not mcj-nos: exit\n";
            (void)!write(STDERR_FILENO, msg, sizeof msg - 1);
            _exit(42);
        }
        uint32_t hdr[3] = {htonl(8), htonl(0), htonl(0)};
        assert(fwrite(hdr, sizeof hdr, 1, stdout) == 1 && !fflush(stdout));
        free(b);
    }
    return 0;
}
""")
subprocess.run(['cc', '-Wall', '-Werror', '-static', '-O2', '-o', d4 / 'w42', d4 / 'w42.c'], check=True)
im4 = d4 / 'image'
subprocess.run([sys.argv[1], 'checkpoint', im4, '--wait-stdin', 'ready', '--', './w42'],
               cwd=d4, check=True, capture_output=True)
with detached():
    client('start', '--daemon', '-W', '1', target=im4).check_returncode()
    pid4 = int((im4 / '.pool' / 'pid').read_text())
    r_first = client('run', target=im4, data=b'exit42')
    assert r_first.returncode == 125, r_first
    r_ok = client('run', target=im4, data=b'ok')
    assert r_ok.returncode == 0, r_ok
    r_second = client('run', target=im4, data=b'exit42')
    assert r_second.returncode == 125, r_second
    client('--shutdown', target=im4).check_returncode()
    wait_server(pid4)

print('mcj-nos pool PASS')
PY
