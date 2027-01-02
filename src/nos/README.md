# mcj-nos (“New Old Stock” / N2O)

Experimental local process images for stock OpenJDK 17 on Linux x86-64. This
is a launcher: no JVM plugin, required daemon, or attachment to unrelated processes.

> **When to use `mcj-nos` vs. `mcj aot`:** For most projects and CI, prefer
> stateless **`mcj aot`** native binaries (`javac`, `turbine`, `d8`, `apksigner`,
> `manifest-merger`, `--seal-plugins` for fixed plugins/processors): they capture
> ~80–93% of peak speedup with `3–10×` less CPU/RAM, zero daemons, and zero
> checkpoint fragility (retry unexpected crashes/signals on stock JDK). For local
> sub-100 ms JAR/AST caching without checkpoints, run the same AOT binaries via
> `mcj-nos pool --exec` (adding `--mcj-gc-trim` / `--mcj-gc-max-heap=<size>` on
> long-lived workers like `turbine`, relying on ~20–50 ms respawn + JDK fallback
> on repeated crashes). Reserve `checkpoint`/`restore` for unsealed Linux JVM
> tools — e.g., `kotlinc` (KSP/KAPT/Compose), dynamic Maven/Gradle annotation
> processors (Lombok, MapStruct, Hilt), or arbitrary JVM CLIs/test runners.
> Also keep build targets fine-grained rather than horizontally bundling into
> mega-targets (which hurts clean parallelism and non-incremental `turbine`).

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
The caller owns cleanup of the ready file. By default, `checkpoint` sets
`LC_ALL=C.UTF-8` in the child environment (and `LOCPATH=/usr/lib/locale` when
an unpacked `C.utf8` directory is present and `LOCPATH` is unset/empty) so
snapshots keep UTF-8 encoding without mmapping a mutable host
`/usr/lib/locale/locale-archive`; pass `--keep-locale` to inherit the caller's
locale unchanged. Restore replaces the launcher in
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
returns 42 for incompatible images or setup failures (printing the exact
mismatched path as `mcj-nos: stale backing file: <path> (...)` when an open or
mapped backing file changed or disappeared); use a cold build instead.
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

A pool runs in the foreground unless explicitly detached. Ordinary `mcj build`, `checkpoint`
and `restore` never start one. Use one dedicated, immutable image per tool and
trusted build, or a dedicated state directory for direct execution. Either
worker must implement the **looping binary protocol** below:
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
  McjNosToolWorker "$work/ready" --cache-jars --cache-max-mb 64
"$nos" pool start "$work/image" --daemon -W 8 --idle-timeout 60 --max-jobs 100
"$nos" pool --status "$work/image"
"$nos" pool run "$work/image" --cwd "$PWD" -- -proc:none --release 17 -d "$work/out" tests/fixtures/CoreTest.java
"$nos" pool --shutdown "$work/image"
```

Pass GC/JIT flags explicitly as above: `checkpoint` launches arbitrary commands
and never alters their arguments.

For fast-starting binaries, `--exec PATH` starts workers directly, with no
checkpoint. Supply an existing, owned 0700 state directory in place of `IMAGE`:

```sh
state=$(mktemp -d)
mcj-nos pool start "$state" --exec ./worker --exec-arg --serve -W 2 --daemon
mcj-nos pool run "$state" -- input.java
mcj-nos pool --shutdown "$state"
# Or launch lazily on the first request:
mcj-nos pool run "$state" --autostart --exec ./worker --exec-arg --serve -W 2 -- input.java
mcj-nos pool --shutdown "$state"
```

`PATH` is resolved from the supervisor's initial cwd, without a shell or
`PATH` search. Repeat `--exec-arg ARG` for each worker argument; everything
after `--` belongs to the job. Direct workers inherit the supervisor's cwd
and environment (`--inherit-cwd` is implicit); `--key-file` is image-only.
Use a separate directory for each binary and configuration and don't replace
them while the pool is running. Clients select a pool by directory, not by
comparing startup flags or binary contents.

A pool starts empty and launches workers on demand, up to `-W` / `--workers`
(default half the online CPUs, clamped to 1–8). Each worker serves at most `--max-jobs` requests (100 by default).
`pool start IMAGE --daemon` detaches with `setsid`, redirects stdio to
`/dev/null`, and returns success only after the socket is listening. To launch
lazily use `pool run IMAGE --autostart -W 8 -- ...`. Concurrent first clients
serialize startup using a short-lived lock on the image metadata, or on
`STATE/lock` for direct workers. Locking and waiting for daemon readiness
share a 15-second deadline. Startup
options are used only by the first client; later ones reuse that pool. `run`
without `--autostart` never starts a server. `--inherit-cwd` on `start` or
`run --autostart` passes the supervisor's initial working directory to each
restore, independently of subsequent per-job `--cwd` metadata.

`--status` reports the server PID, worker counts, successful framed replies
(including tool errors), queued requests, summed worker RSS in KiB, uptime,
and total OS threads across the supervisor and workers. `--shutdown` stops
accepting requests, drains accepted jobs and reaps workers. Calling it again
when no server is listening succeeds.
SIGINT or SIGTERM instead cancels outstanding work and returns 125 to an
in-progress `--shutdown` client. The server exits after
`--idle-timeout` seconds without work (60 by default); `--job-timeout` bounds
an assigned job including worker startup (300 seconds). A worker failure returns 125
without replaying a potentially non-idempotent job. Later requests boot a
replacement. When a restored worker fails `mcj-nos restore` during startup with
exit status 42 (for example, a stale backing file or mismatched key file), the
pool instead forwards exit status 42 and the `mcj-nos:` stderr diagnostic to the
calling and queued `pool run` clients, stops accepting new requests, lets any
already-running workers finish, and exits cleanly so callers can re-checkpoint
without a retry storm. Direct `--exec` workers and restored workers that fail
after starting still return 125. Each client receives the tool's exit status and exact output bytes.

Default endpoint: `IMAGE/.pool/control.sock` (0600). The server holds an
exclusive `flock` on a persistent private 0600 `<socket>.lock` file inside the
owned 0700 parent directory, checks peer UIDs, and removes the socket and PID
file on exit (keeping `<socket>.lock` across restarts to avoid lock/unlink
races). If the default name would exceed the Unix socket limit, all commands use
`/tmp/mcj-nos-<uid>/<hash>/control.sock` (owned directories, mode 0700). The
hash uses the canonical image or state path, independent of `XDG_RUNTIME_DIR`.
Alternatively pass the same `--socket /short/private/worker.sock` to every
command, in an owned private 0700 directory (multiple pools with distinct
`--socket` paths may share that directory). After an unclean exit, startup can
replace an owned, private socket with no listener and its private PID file.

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

The optional source-only javac harness resolves ordinary javac paths and UTF-8
`@argfiles` against the job directory, including quoted paths, comments,
escapes and nesting up to 32 files. `@@` escapes a literal `@`. It strips `-J`
launcher arguments: set actual VM options when taking the checkpoint. With no
explicit classpath argument or `CLASSPATH` entry, javac chooses its default.
Processors and plugins run with the VM's original cwd and environment; use only
trusted inputs.

`--cache-jars` enables a per-worker LRU of indexed, decompressed JAR contents.
Every job checks device, inode (or canonical path if unavailable), nanosecond
modification time and size. JARs close immediately and compilation errors do
not invalidate the cache. Each job indexes packages in the JARs selected by
its classpath and `--release`, including multi-release overlays. Exact lookups
visit only matching JARs, recursive listings use the sorted package prefix,
and live directory lookups are merged in classpath order to preserve shadowing.
Cached jobs require an explicit classpath, `-proc:none` and non-module Java
sources. `-encoding`, `-sourcepath`, `-Xlint:*`, `-XD*` and `--add-exports`
are supported subject to ordinary javac restrictions. Missing, oversized or
unsupported archives, manifest `Class-Path` dependencies, processors and other
unsupported options delegate the job to ordinary javac.

Use `--cache-max-mb N` at checkpoint time to bound cached uncompressed bytes
(default 512 MiB per worker, excluding index overhead and in-flight jobs).
Choose a budget well below the VM heap limit; the example's small heap is for
small jobs. `--cache-stats` appends cumulative hit/miss, eviction and byte
counts to each job's stderr, excluding warmup. Do not modify JARs during
compilation or preserve every metadata stamp when rewriting an input.

Run `tests/nos/test_pool.sh` for native lifecycle checks,
`tests/nos/test_pool_jars.sh` for file replacement/invalidation, and
`tests/nos/bench_pool.py` for 240 jobs rotating through overlapping JAR subsets
with eight-way parallelism, compared to stateless restore. The benchmark checks each exit and output and hashes all class files;
reported memory is sampled aggregate process RSS (shared pages counted per PID).
