# mcj-nos (“New Old Stock” / N2O)

Experimental local process images for stock OpenJDK 17 on Linux x86-64. This
is a launcher: no JVM plugin, daemon, or attachment to unrelated processes.

```sh
cmake -S . -B build
cmake --build build --target mcj-nos
JAVA_HOME=/absolute/path/to/jdk-17 tests/nos/run.sh
```

The host needs recent glibc (tested with 2.43), 4 KiB pages, and permission to
use ptrace, pagemap and pidfd_getfd with the launcher's own child. Tests use a
static glibc executable, AVX2 when available, and stock OpenJDK 17.

## Example

Only use trusted code, private directories and scrubbed environments. The image
contains **the full private state of the application**, including environment,
args, heap, and stacks. Treat it like an executable, never a portable data file.
The image key is a cache invalidator, **not** an authentication mechanism.

```sh
# Inside a private working directory with the application's classes on disk:
env -i PATH=/usr/bin:/bin HOME="$PWD" /path/to/mcj-nos checkpoint ./image \
  --wait-stdin "$PWD/ready" --key-file inputs.txt --timeout-ms 120000 -- \
  /path/to/jdk-17/bin/java -XX:-UsePerfData -XX:+DisableAttachMechanism \
  -cp . Main "$PWD/ready"
printf 'first request\n' | /path/to/mcj-nos restore ./image --key-file inputs.txt
printf 'second request\n' | /path/to/mcj-nos restore ./image --key-file inputs.txt
```

`Main` warms up, creates the ready file, then blocks in a read on `System.in`.
Use absent paths for both the image and ready file. Checkpoint supplies a
private, empty stdin pipe and waits for the ready marker and idle threads.
After capturing the child it kills it and publishes the image by atomic rename.
The caller owns cleanup of the ready file. Restore replaces the launcher in
place, restarting the read with the new caller's stdin. Stdout and stderr are
also inherited; **environment is from checkpoint**, and the working directory
defaults to the checkpoint directory unless overridden with `--cwd DIR` or
`--inherit-cwd` (note that for JVMs, `--cwd` / `--inherit-cwd` updates the
process OS working directory while the JVM's cached `user.dir` property remains
from checkpoint). Restores can run in parallel if the application isolates its
own outputs.

Restore reads v3 `pages.bin` eagerly with four workers, including the launcher.
Private dirty pages are copied into the restored mappings before threads resume,
so subsequent heap writes avoid file-backed copy-on-write faults. The backing
file is closed before applying final protections. If a saved executable region
has image pages on a `noexec` filesystem, restore returns 42 instead of copying
them. Keep images on a filesystem that permits executable mappings.

The optional key file should identify JVM flags, program and toolchain versions,
and any other build inputs not covered by open files and mappings. Restore
returns 42 for incompatible images or setup failures; use a cold build instead.
Recreate images after changing the engine. Metadata is checksummed, and pages
are checked for length, not content. Do not modify an image or its dependencies
while it is in use.

## Limits

* Cooperative, quiescent checkpoints only: one stdin reader, other threads in
  futex waits, sleeps or signal waits. Relative waits restart. Do not hold
  robust, recursive, or owner-sensitive locks, or rely on pending signals or
  cached PIDs/TIDs. In particular avoid initializing `ProcessHandle.current()`
  before checkpoint: the JDK can retain the original PID.
* Descriptors above stderr must be independently reopenable regular files,
  `/dev/{null,random,urandom}`, or the JDK NIO closed-peer EOF socket. Live
  sockets, pipes, deleted files and writable shared mappings are rejected.
  Shared file offsets and locks are not preserved.
* Restore checks boot ID, kernel release, vDSO, CPU, and file identity. This is
  not migration, sandboxing, or a recreation of every `/proc` field. The launcher
  executable link and a scratch memory region remain.


## Opt-in worker pool

A pool runs in the foreground until shutdown. Ordinary `mcj build`, `checkpoint`
and `restore` never start one. Use one dedicated, immutable image per tool and
trusted build. The image must implement the **looping binary protocol** below:
a one-shot program that waits for EOF before answering is not a pool worker.

Example from the repository root, with `JAVA_HOME` pointing to stock JDK 17:

```sh
nos=$PWD/build/mcj-nos
work=$(mktemp -d)
"$JAVA_HOME/bin/javac" -d "$work" runner/McjNosToolWorker.java
env -i PATH=/usr/bin:/bin HOME="$work" "$nos" checkpoint "$work/image" \
  --wait-stdin "$work/ready" -- "$JAVA_HOME/bin/java" -Xms32m -Xmx256m \
  -XX:+UseParallelGC -XX:ParallelGCThreads=2 -XX:CICompilerCount=2 \
  -XX:-UsePerfData -XX:+DisableAttachMechanism -cp "$work" \
  McjNosToolWorker "$work/ready" --cache-jars
"$nos" pool start "$work/image" -W 8 --idle-timeout 60 --max-jobs 100 &
server=$!
# Wait for the endpoint before submitting the first job.
until "$nos" pool --status "$work/image" 2>/dev/null; do
  kill -0 "$server" || exit 1
  sleep 0.05
done
"$nos" pool run "$work/image" --cwd "$PWD" -- -proc:none -d "$work/out" tests/fixtures/CoreTest.java
"$nos" pool --shutdown "$work/image"
wait "$server"
```

Pass GC/JIT flags explicitly as above: `checkpoint` launches arbitrary commands
and never alters their arguments. A pool starts empty and restores workers on
demand, up to `-W` / `--workers` (default half the online CPUs, clamped to
1–8). Each worker serves at most `--max-jobs` requests (100 by default).
`--status` reports the server PID, worker counts, successful framed replies
(including tool errors), queued requests, summed worker RSS in KiB and uptime.
`--shutdown` stops accepting requests, drains accepted jobs and reaps workers.
SIGINT or SIGTERM instead cancels outstanding work and returns 125 to an
in-progress `--shutdown` client. The server exits after
`--idle-timeout` seconds without work (60 by default); `--job-timeout` bounds
an assigned job including restore (300 seconds). A worker failure returns 125
without replaying a potentially non-idempotent job. Later requests boot a
replacement. Each client receives the tool's exit status and exact output bytes.

Default endpoint: `IMAGE/.pool/control.sock` (0600). The server holds an
exclusive `flock` on the private 0700 directory itself, checks peer UIDs and
removes socket and PID file on exit. For long image paths pass the same
`--socket /short/private/worker.sock` to every command. Use a dedicated private
parent directory for that socket and keep it exclusive to this image.

### Binary protocol

All numbers are unsigned big-endian 32-bit. `field(x)` means a length in bytes
followed by `x`, excluding the length itself. Frames are limited to 64 MiB.
A local AF_UNIX stream client sends one opcode byte: `S` for status, `Q` for
shutdown, or `R` followed by a request frame. It receives one reply frame.
The pool sends **only** request frames to each worker's stdin and reads reply
frames from stdout in sequence. Flush after each response; clean EOF between
requests ends the loop. Reserve the worker's stderr for service diagnostics.

```text
request = field(field(absolute cwd) + env count + field(KEY=VALUE)... + payload)
reply   = field(exit status 0..255 + field(stdout bytes) + stderr bytes)
```

`pool run` (alias `exec`) takes the opaque payload from stdin, or joins all
arguments after `--` as individually NUL-terminated strings. Cwd defaults to
the caller's current directory. Only explicit `--env KEY=VALUE` entries are
sent. Cwd and environment are UTF-8 **job metadata**: the worker interprets
them, not a process-wide `chdir` or `setenv` in the restored VM.

The optional source-only javac harness resolves ordinary javac path arguments
against that cwd, honors explicit `CLASSPATH`, and requires expanded argfiles.
Processors and plugins execute inside the VM with its original environment;
use trusted inputs only. `--cache-jars` reuses one file manager only for simple
`-proc:none` jobs with an immutable JAR-only classpath. Each request checks the
ordered paths, device, inode, nanosecond modification time and size; any change
closes and replaces the manager. Directories, manifest classpaths and unsupported
options fall back to a fresh javac invocation. As with any metadata cache, do
not modify a JAR in place while compiling or deliberately preserve every stamp.

Run `tests/nos/test_pool.sh` for native lifecycle checks,
`tests/nos/test_pool_jars.sh` for file replacement/invalidation, and
`tests/nos/bench_pool.py` for a 240-job, eight-way comparison with stateless
restore. The benchmark checks each exit and output and hashes all class files;
reported memory is sampled aggregate process RSS (shared pages counted per PID).
