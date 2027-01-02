#!/usr/bin/env bash
# End-to-end regression test for FR-66: lifting the hardcoded 1,020 FD limit
# in mcj-nos checkpoint/restore (including >= 1,300 open FDs across 1020..1352,
# sparse FD 4100 >= 4096, automatic soft RLIMIT_NOFILE raise + restore,
# hard RLIMIT_NOFILE error reporting, and McjNosJunitWrapper with 1,150+ JARs).
# Overrides: NOS, JAVA_HOME, WRAPPER_JAR.
set -euo pipefail
ulimit -c 0
umask 077

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
nos=${NOS:-$root/build/mcj-nos}
wrapper_jar=${WRAPPER_JAR:-$root/runner/mcj-nos-junit-wrapper.jar}

if [[ ! -x $nos ]]; then
    echo "Building mcj-nos..."
    cmake -S "$root" -B "$root/build" -DCMAKE_BUILD_TYPE=Release >/dev/null
    cmake --build "$root/build" -j4 --target mcj-nos
fi
nos=$(realpath "$nos")

hard_lim=$(ulimit -Hn)
if [[ $hard_lim != unlimited && $hard_lim -lt 8192 ]]; then
    echo "SKIP: test_high_fds.sh requires hard RLIMIT_NOFILE >= 8192 (have $hard_lim)"
    exit 0
fi

t=$(mktemp -d "${TMPDIR:-/tmp}/nos-high-fds.XXXXXXXX")
trap 'rm -rf "$t"' EXIT

run() { env -i PATH=/usr/bin:/bin HOME="$t" "$@"; }
restore() { run timeout 20 "$nos" restore "$@"; }

echo "[1/4] Native C test: 1,350 contiguous FDs (3..1352) + sparse FD 4100 + mmap"
cat > "$t/high_fds.c" <<'EOF'
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

enum {
    N_FILES = 1350,
    SPARSE_FD = 4100,
    GUEST_SOFT_LIMIT = 8192
};

static void make_expected(char *buf, size_t cap, int idx) {
    snprintf(buf, cap, "FILE_IDX=%04d_TAG=%08x_PAYLOAD_0123456789abcdef\n",
             idx, (unsigned)(idx * 2654435761u));
}

int main(int argc, char **argv) {
    assert(argc == 3);
    const char *dir = argv[1];
    const char *ready = argv[2];

    // Raise guest soft RLIMIT_NOFILE to GUEST_SOFT_LIMIT before opening high FDs.
    struct rlimit rl;
    assert(getrlimit(RLIMIT_NOFILE, &rl) == 0);
    if (rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur < GUEST_SOFT_LIMIT) {
        rl.rlim_cur = GUEST_SOFT_LIMIT;
        assert(setrlimit(RLIMIT_NOFILE, &rl) == 0);
    } else if (rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur > GUEST_SOFT_LIMIT) {
        rl.rlim_cur = GUEST_SOFT_LIMIT;
        assert(setrlimit(RLIMIT_NOFILE, &rl) == 0);
    }

    int fds[N_FILES];
    off_t offsets[N_FILES];
    int cloexec[N_FILES];
    char path[512];
    char expected[128];

    for (int i = 0; i < N_FILES; ++i) {
        snprintf(path, sizeof path, "%s/f_%04d.dat", dir, i);
        int flags = O_RDONLY | ((i & 1) ? O_CLOEXEC : 0);
        int fd = open(path, flags);
        assert(fd >= 3);
        off_t off = (off_t)((i % 17) + 3);
        assert(lseek(fd, off, SEEK_SET) == off);
        fds[i] = fd;
        offsets[i] = off;
        cloexec[i] = (i & 1) ? FD_CLOEXEC : 0;
    }

    // Verify we actually crossed the old 1020 barrier.
    int max_contig = fds[N_FILES - 1];
    assert(max_contig >= 1350);

    // Also mmap one of the open read-only files to test FD+mapping reuse.
    char *mapped = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fds[1025], 0);
    assert(mapped != MAP_FAILED);

    // Also place a sparse FD at SPARSE_FD (>= 4096) with O_CLOEXEC and non-zero offset.
    snprintf(path, sizeof path, "%s/f_sparse.dat", dir);
    int raw_sparse = open(path, O_RDONLY | O_CLOEXEC);
    assert(raw_sparse >= 3);
    assert(dup3(raw_sparse, SPARSE_FD, O_CLOEXEC) == SPARSE_FD);
    assert(close(raw_sparse) == 0);
    assert(lseek(SPARSE_FD, 11, SEEK_SET) == 11);

    int old_pid = getpid();
    int rf = open(ready, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(rf >= 0);
    assert(close(rf) == 0);

    char inbuf[32];
    assert(fgets(inbuf, sizeof inbuf, stdin) != NULL);

    int new_pid = getpid();
    assert(new_pid != old_pid);

    // Verify restored guest soft RLIMIT_NOFILE.
    struct rlimit after_rl;
    assert(getrlimit(RLIMIT_NOFILE, &after_rl) == 0);
    assert(after_rl.rlim_cur == GUEST_SOFT_LIMIT);

    // Verify mmapped read-only file content.
    make_expected(expected, sizeof expected, 1025);
    assert(memcmp(mapped, expected, strlen(expected)) == 0);

    // Verify every single contiguous FD (3..1352): offset, FD_CLOEXEC, exact tail bytes.
    char buf[128];
    for (int i = 0; i < N_FILES; ++i) {
        int fd = fds[i];
        off_t cur = lseek(fd, 0, SEEK_CUR);
        if (cur != offsets[i]) {
            fprintf(stderr, "FD %d (idx %d): offset=%ld want=%ld\n", fd, i, (long)cur, (long)offsets[i]);
            return 10;
        }
        int fdflags = fcntl(fd, F_GETFD);
        if ((fdflags & FD_CLOEXEC) != cloexec[i]) {
            fprintf(stderr, "FD %d (idx %d): cloexec=%d want=%d\n", fd, i, fdflags & FD_CLOEXEC, cloexec[i]);
            return 11;
        }
        make_expected(expected, sizeof expected, i);
        const char *want = expected + offsets[i];
        size_t want_len = strlen(want);
        ssize_t n = read(fd, buf, sizeof buf - 1);
        if (n != (ssize_t)want_len || memcmp(buf, want, want_len) != 0) {
            fprintf(stderr, "FD %d (idx %d): read mismatch (n=%zd want=%zu)\n", fd, i, n, want_len);
            return 12;
        }
    }

    // Verify sparse FD 4100.
    assert(lseek(SPARSE_FD, 0, SEEK_CUR) == 11);
    assert((fcntl(SPARSE_FD, F_GETFD) & FD_CLOEXEC) == FD_CLOEXEC);
    make_expected(expected, sizeof expected, 9999);
    const char *want_sparse = expected + 11;
    ssize_t sn = read(SPARSE_FD, buf, sizeof buf - 1);
    assert(sn == (ssize_t)strlen(want_sparse));
    assert(memcmp(buf, want_sparse, (size_t)sn) == 0);

    // Scan /proc/self/fd: verify no leaked temporary FDs above SPARSE_FD or in gaps.
    DIR *d = opendir("/proc/self/fd");
    assert(d != NULL);
    int dir_fd = dirfd(d);
    int counted = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        int n = atoi(de->d_name);
        if (n == dir_fd) continue;
        if (n > SPARSE_FD) {
            fprintf(stderr, "LEAKED high FD %d > %d\n", n, SPARSE_FD);
            return 13;
        }
        if (n > max_contig && n != SPARSE_FD) {
            fprintf(stderr, "UNEXPECTED FD %d in gap\n", n);
            return 14;
        }
        ++counted;
    }
    closedir(d);
    // Expected: 0, 1, 2 + N_FILES + SPARSE_FD
    assert(counted == 3 + N_FILES + 1);

    printf("HIGH_FDS_OK pid=%d old=%d count=%d max_contig=%d sparse=%d nofile=%lu input=%s",
           new_pid, old_pid, N_FILES + 1, max_contig, SPARSE_FD, (unsigned long)after_rl.rlim_cur, inbuf);
    return 0;
}
EOF

cc -Wall -Wextra -Werror -O2 -o "$t/high_fds" "$t/high_fds.c"
mkdir -p "$t/data"
python3 - "$t/data" <<'PY'
import os, sys
d = sys.argv[1]
for i in range(1350):
    tag = (i * 2654435761) & 0xffffffff
    with open(os.path.join(d, f"f_{i:04d}.dat"), "w") as f:
        f.write(f"FILE_IDX={i:04d}_TAG={tag:08x}_PAYLOAD_0123456789abcdef\n")
tag = (9999 * 2654435761) & 0xffffffff
with open(os.path.join(d, "f_sparse.dat"), "w") as f:
    f.write(f"FILE_IDX=9999_TAG={tag:08x}_PAYLOAD_0123456789abcdef\n")
PY

run "$nos" checkpoint "$t/im_high" --wait-stdin "$t/high.ready" -- "$t/high_fds" "$t/data" "$t/high.ready"

# Restore 1a: normal soft limit
printf 'normal\n' | restore "$t/im_high" > "$t/r1a.out"
cat "$t/r1a.out"
grep -q '^HIGH_FDS_OK .* count=1351 max_contig=1352 sparse=4100 nofile=8192 input=normal$' "$t/r1a.out"

# Restore 1b: caller has tight soft RLIMIT_NOFILE=1024 (auto-raised during restore, then guest 8192 restored)
(
    ulimit -Sn 1024
    printf 'lowsoft\n' | restore "$t/im_high" > "$t/r1b.out"
)
cat "$t/r1b.out"
grep -q '^HIGH_FDS_OK .* count=1351 max_contig=1352 sparse=4100 nofile=8192 input=lowsoft$' "$t/r1b.out"

# Restore 1c: parallel restores
printf 'parA\n' | restore "$t/im_high" > "$t/r1c_a.out" & p1=$!
printf 'parB\n' | restore "$t/im_high" > "$t/r1c_b.out" & p2=$!
wait "$p1" "$p2"
grep -q 'input=parA$' "$t/r1c_a.out"
grep -q 'input=parB$' "$t/r1c_b.out"
[[ $(awk '{print $2}' "$t/r1c_a.out") != $(awk '{print $2}' "$t/r1c_b.out") ]]

echo "[2/4] Hard RLIMIT_NOFILE too low returns exit 42 with clear diagnostic"
low_hard_rc=0
(
    ulimit -Hn 2048 -Sn 2048
    printf 'fail\n' | restore "$t/im_high" > "$t/r2.out" 2> "$t/r2.err"
) || low_hard_rc=$?
[[ $low_hard_rc -eq 42 ]] || { echo "FAIL: expected exit 42 on low hard RLIMIT_NOFILE, got $low_hard_rc" >&2; cat "$t/r2.err" >&2; exit 1; }
grep -q 'RLIMIT_NOFILE hard limit (2048) too low' "$t/r2.err" || { cat "$t/r2.err" >&2; exit 1; }

# Also verify small-FD image still succeeds under tight hard RLIMIT_NOFILE=1024
mkdir -p "$t/small"
cc -Wall -Werror -static -O2 -o "$t/small/basic_small" "$here/basic.c"
printf abc > "$t/small/data"
(cd "$t/small" && run SNAP=yes "$nos" checkpoint "$t/im_small" --wait-stdin "$t/small.ready" -- "$t/small/basic_small" "$t/small.ready")
(
    ulimit -Hn 1024 -Sn 1024
    printf 'tight\n' | restore "$t/im_small" > "$t/r2_small.out"
)
grep -q 'input=tight' "$t/r2_small.out"

echo "[3/4] Real McjNosJunitWrapper + JDK 17 with 1,150 open JARs on classpath"
jdk=${JAVA_HOME:-$HOME/.cache/mulingo-toolchain/jdk-17}
if [[ ! -x $jdk/bin/javac ]]; then
    javac_path=$(command -v javac || true)
    if [[ -n $javac_path ]]; then
        jdk=$(dirname "$(dirname "$(readlink -f "$javac_path")")")
    fi
fi
if [[ ! -x $jdk/bin/javac || ! -x $jdk/bin/java || ! -f $wrapper_jar ]]; then
    echo "SKIP [3/4]: JDK 17 or $wrapper_jar unavailable"
    echo "HIGH_FDS_TEST_PASS"
    exit 0
fi
wrapper_jar=$(realpath "$wrapper_jar")

mkdir -p "$t/jars" "$t/j-src" "$t/j-cls" "$t/ov-src" "$t/ov-cls"
python3 - "$t/jars" "$t/cp.argfile" "$wrapper_jar" "$t/j-cls" <<'PY'
import os, sys, zipfile
jdir, argfile, wrapper_jar, jcls = sys.argv[1:5]
cp_entries = [wrapper_jar, jcls]
for i in range(1150):
    jp = os.path.join(jdir, f"lib_{i:04d}.jar")
    with zipfile.ZipFile(jp, "w", compression=zipfile.ZIP_STORED) as zf:
        zf.writestr(f"meta/item_{i:04d}.txt", f"JAR_ITEM={i:04d}\n")
    cp_entries.append(jp)
with open(argfile, "w") as f:
    f.write("-cp\n" + ":".join(cp_entries) + "\n")
PY

cat > "$t/j-src/ManyJarsWarmup.java" <<'EOF'
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;

public final class ManyJarsWarmup {
    public static String readItem(ClassLoader cl, int idx) throws Exception {
        String res = String.format("meta/item_%04d.txt", idx);
        try (InputStream is = cl.getResourceAsStream(res)) {
            if (is == null) throw new AssertionError("missing resource " + res);
            return new String(is.readAllBytes(), StandardCharsets.UTF_8).trim();
        }
    }

    public static void main(String[] args) throws Exception {
        ClassLoader cl = ManyJarsWarmup.class.getClassLoader();
        // Reading the last JAR forces URLClassPath to open all 1,150 JAR FDs.
        String last = readItem(cl, 1149);
        if (!"JAR_ITEM=1149".equals(last)) throw new AssertionError("bad last: " + last);
        String mid = readItem(cl, 1020);
        if (!"JAR_ITEM=1020".equals(mid)) throw new AssertionError("bad mid: " + mid);
        long openFds;
        try (var stream = Files.list(Path.of("/proc/self/fd"))) {
            openFds = stream.count();
        }
        if (openFds < 1150) {
            throw new AssertionError("expected >= 1150 open FDs, saw " + openFds);
        }
    }
}
EOF

run "$jdk/bin/javac" -J-XX:-UsePerfData --release 17 -d "$t/j-cls" "$t/j-src/ManyJarsWarmup.java"

cat > "$t/ov-src/ManyJarsVerifyMain.java" <<'EOF'
import java.nio.file.Files;
import java.nio.file.Path;

public final class ManyJarsVerifyMain {
    public static void main(String[] args) throws Exception {
        ClassLoader cl = Thread.currentThread().getContextClassLoader();
        String a = ManyJarsWarmup.readItem(cl, 0);
        String b = ManyJarsWarmup.readItem(cl, 1020);
        String c = ManyJarsWarmup.readItem(cl, 1149);
        if (!"JAR_ITEM=0000".equals(a) || !"JAR_ITEM=1020".equals(b) || !"JAR_ITEM=1149".equals(c)) {
            throw new AssertionError("mismatch: " + a + " / " + b + " / " + c);
        }
        long openFds;
        try (var stream = Files.list(Path.of("/proc/self/fd"))) {
            openFds = stream.count();
        }
        System.out.println("MANY_JARS_OK fds=" + openFds + " items=" + a + "," + b + "," + c);
    }
}
EOF
run "$jdk/bin/javac" -J-XX:-UsePerfData --release 17 -cp "$t/j-cls" -d "$t/ov-cls" "$t/ov-src/ManyJarsVerifyMain.java"

run "$nos" checkpoint "$t/im_jars" \
    --wait-stdin "$t/jars.ready" \
    --timeout-ms 120000 -- \
    "$jdk/bin/java" -Xmx256m \
    -XX:+UseParallelGC -XX:ParallelGCThreads=2 -XX:CICompilerCount=2 \
    -XX:-UsePerfData -XX:+DisableAttachMechanism \
    "@$t/cp.argfile" \
    McjNosJunitWrapper \
    --ready-file "$t/jars.ready" \
    --warmup-main ManyJarsWarmup \
    > "$t/jars_ckpt.out"
grep -qx 'MCJ_NOS_READY' "$t/jars_ckpt.out"

echo "[4/4] Restore 1,150-JAR JVM under tight soft ulimit -Sn 1024 + --overlay"
(
    ulimit -Sn 1024
    printf -- '--main ManyJarsVerifyMain --overlay "%s"\n' "$t/ov-cls" \
        | restore "$t/im_jars" > "$t/jars_rest.out"
)
cat "$t/jars_rest.out"
grep -q '^MANY_JARS_OK fds=.* items=JAR_ITEM=0000,JAR_ITEM=1020,JAR_ITEM=1149$' "$t/jars_rest.out"

echo "HIGH_FDS_TEST_PASS"
