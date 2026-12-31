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
import os, signal, struct, subprocess, sys, time
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from pathlib import Path

pool = [sys.argv[1], 'pool']
image = Path.cwd() / 'image'
control = image / '.pool'
sock = control / 'control.sock'
pidfile = control / 'pid'
ledger = Path('workers')


def client(command, *args, data=b''):
    return subprocess.run([*pool, command, image, *args], input=data,
                          capture_output=True, timeout=10)


def status(**expected):
    deadline = time.monotonic() + 8
    while True:
        result = client('--status')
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
        status(pid=proc.pid, workers=0, active=0, idle=0, jobs=0, queued=0)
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


def job(tag, data=b'', fail=False):
    cwd = Path.cwd() / ('job ' + tag)
    cwd.mkdir()
    env = ['TAG=' + tag + ' = test', 'EMPTY=']
    result = client('run', '--cwd', cwd, '--env', env[0], '--env', env[1], data=data)
    assert result.returncode == (23 if fail else 0), result
    assert result.stderr == (b'\0stderr\xff\n\0' if fail else b''), result.stderr
    assert result.stdout[4:] == field(cwd) + struct.pack('!I', 2) + b''.join(map(field, env)) + data, tag
    return struct.unpack('!I', result.stdout[:4])[0]


with server('-W', '1', '--max-jobs', '2'):
    first = job('A')
    status(max_workers=1, workers=1, active=0, idle=1, jobs=1, queued=0)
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
            status(max_workers=2, workers=2, active=2, idle=0, queued=6)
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
            status(active=1)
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

print('mcj-nos pool PASS')
PY
