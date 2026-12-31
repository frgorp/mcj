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
