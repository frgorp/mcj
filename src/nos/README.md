# mcj-nos (“New Old Stock” / N2O)

Experimental local process images for upstream OpenJDK **17-crac+6** on Linux
x86-64. This is a launcher, **not** a JVM plugin or an engine to pass to
`-XX:CREngine`. No daemon, capabilities, or tracing of an unrelated process.

```sh
cmake -S . -B build
cmake --build build --target mcj-nos
CRAC_JDK=/absolute/path/to/17-crac+6 tests/nos/run.sh
```

The host needs recent glibc (tested with 2.43), a kernel supporting ptrace of
one's own child, pagemap, rseq, `PR_SET_MM_MAP`, and 4 KiB pages. Tests use a
static glibc executable, AVX2 when available, and the upstream JDK if supplied.

## Example

Only use trusted code, private directories and scrubbed environments. The image
contains **the full private state of the application**, including environment,
args, heap, and stacks. Treat it like an executable, never a portable data file.
The image key is a cache invalidator, **not** an authentication mechanism.

```sh
# Inside a private working directory with the application's classes on disk:
env -i PATH=/usr/bin:/bin HOME="$PWD" /path/to/mcj-nos checkpoint ./image \
  --key-file inputs.txt --timeout-ms 60000 -- /path/to/17-crac+6/bin/java \
  -XX:-UsePerfData -XX:CREngine=/bin/true -XX:CRaCCheckpointTo="$PWD/crac" \
  -cp . Main
env -i PATH=/usr/bin:/bin HOME="$PWD" ZREQ=job1 /path/to/mcj-nos restore ./image \
  --key-file inputs.txt
```

`Main` must call `jdk.crac.Core.checkpointRestore()` after warming up. Use an
absent image path separate from the JVM's CRaC directory. Checkpoint kills the
child, publishing the completed image by rename. Restore replaces the launcher
in place; no parent process or Java startup is required. Restores may run in
parallel if the application isolates its own outputs. The caller's environment
is sent to Java through a private CRaC request in `/dev/shm`. `--wait-sigstop`
instead accepts `raise(SIGSTOP)` from the initial thread of a native test
program; native environments are part of the saved state.

The optional key file should identify JVM flags, program and toolchain versions,
and any other build inputs not covered by open files and mappings. Restore
returns 42 for incompatible images or setup failures; use a cold build instead.
Recreate images after changing the engine. Metadata is checksummed, and pages
are checked for length, not content. Do not modify an image or its dependencies
while it is in use.

## Limits

* Cooperative, quiescent checkpoints only: one CRaC signal wait, otherwise
  futex waiters. No held robust, recursive, or owner-sensitive locks. Do not
  rely on pending signals, application-cached PIDs/TIDs, or ProcessHandle
  initialized before checkpoint; this JDK retains that handle's original PID.
* Only stdin/out/err are inherited. Other open descriptors must be independently
  reopenable regular files or `/dev/{null,random,urandom}`. No sockets, pipes,
  deleted files, writable shared mappings, shared file offsets, or file locks.
* A restore uses the original cwd, addresses, and glibc TID layout, validating
  kernel release, vDSO, CPU and file identity. It is not migration, sandboxing,
  or a recreation of every `/proc` field. The launcher executable link and a
  small scratch region remain. No runner or compiler integration is implied.
