#!/usr/bin/env bash
# Linux x86-64, glibc, stock OpenJDK 17, ptrace of own children.
set -euo pipefail
ulimit -c 0
umask 077
here=$(cd "$(dirname "$0")" && pwd)
nos=$(realpath "${NOS:-$here/../../build/mcj-nos}")
jdk=${JAVA_HOME:-$HOME/.cache/mulingo-toolchain/jdk-17}
t=$(mktemp -d "${TMPDIR:-/tmp}/nos.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
cd "$t"
run() { env -i PATH=/usr/bin:/bin HOME="$t" "$@"; }
restore() { run timeout 15 "$nos" restore "$@"; }
stale() {
    local result=0
    restore im --key-file key </dev/null || result=$?
    [[ $result == 42 ]]
}
reject() {
    local result=0
    run "$nos" checkpoint "$1" --wait-stdin "$1.ready" --timeout-ms 1000 -- "${@:2}" || result=$?
    [[ $result == 1 && ! -e $1 ]]
}
# Each restore must use only the new caller's stdin, stdout, and stderr.
payload() {
    local name=$1 expected=$2
    shift 2
    printf '%s\n' "$name" | restore "$@" >"$name" 2>"$name.err" || { cat "$name.err"; return 1; }
    cat "$name"
    grep -q "input=$name" "$name"
    grep -q "$expected" "$name"
    if [[ $name == im* ]]; then
        grep -qx "received $name" "$name.err"
        grep -q "private=${name:2:1} " "$name"
    fi
}
series() {
    local im=$1 expected=$2
    shift 2
    payload "${im}1" "$expected" "$im" "$@"
    payload "${im}2" "$expected" "$im" "$@"
    payload "${im}3" "$expected" "$im" "$@" & a=$!
    payload "${im}4" "$expected" "$im" "$@" & b=$!
    wait "$a"
    wait "$b"
    [[ $(awk '{print $2}' "$im"{1,2,3,4} | sort -u | wc -l) == 4 ]]
}

cc -Wall -Werror -static -O2 -o basic "$here/basic.c"
printf abc > data
echo v1 > key
run SNAP=yes "$nos" checkpoint im --key-file key --wait-stdin ready -- ./basic ready
[[ $(stat -c %a im) == 700 && $(stat -c %a im/meta.bin) == 600 && $(stat -c %a im/pages.bin) == 600 ]]
[[ $(( $(stat -c %s im/pages.bin) % 4096 )) == 0 ]]
before=$(cksum im/pages.bin)
series im counter=42 --key-file key
[[ $(cksum im/pages.bin) == "$before" ]]

echo v2 > key
stale
echo v1 > key
chmod 0644 im/pages.bin
stale
chmod 0600 im/pages.bin
chmod 0755 im
stale
chmod 0700 im
touch -r data timestamp
touch -d @1234 data
stale
touch -r timestamp data
touch -r basic timestamp
touch -d @1234 basic
stale
touch -r timestamp basic
cp im/pages.bin saved-pages
truncate -s -1 im/pages.bin
stale
mv saved-pages im/pages.bin
cp im/meta.bin original
# A v2 image must force a cold rebuild rather than invoke the restorer.
printf '\002' | dd of=im/meta.bin bs=1 seek=7 conv=notrunc status=none
stale
cp original im/meta.bin
boot=$(cat /proc/sys/kernel/random/boot_id)
# Alter only our copy of the saved boot ID, never the host's state.
LC_ALL=C sed -i "s/$boot/XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX/" im/meta.bin
! cmp -s original im/meta.bin
stale
truncate -s 4 im/meta.bin
stale
reject live /usr/bin/env TEST_SOCKET=1 ./basic live.ready
reject pipe /usr/bin/env TEST_PIPE=1 ./basic pipe.ready
reject early /bin/false
reject late /bin/sleep 10

if grep -qw avx2 /proc/cpuinfo; then
    cc -Wall -Werror -O2 -mavx2 -pthread -o threads "$here/threads.c"
    run "$nos" checkpoint mt --wait-stdin mt.ready -- ./threads mt.ready
    for i in 1 2; do printf x | restore mt; done
else
    echo 'SKIP threads (requires AVX2)'
fi

run "$jdk/bin/javac" -J-XX:-UsePerfData -d . "$here/Hello.java"
run "$nos" checkpoint jvm --wait-stdin java.ready -- "$jdk/bin/java" -Xmx256m \
    -XX:+UseParallelGC -XX:ActiveProcessorCount=4 -XX:-UsePerfData \
    -XX:+DisableAttachMechanism -cp . Hello java.ready
series jvm 'threads=3 bytes=52428800'

# FR-27(a): restore --cwd / --inherit-cwd against a single checkpoint image.
cc -Wall -Werror -static -O2 -o cwd_bin "$here/cwd.c"
mkdir -p dirA dirB dirC dirGone
printf 'from-dirA\n' > dirA/in.txt
printf 'from-dirB\n' > dirB/in.txt
printf 'from-dirC\n' > dirC/in.txt
printf 'not-a-dir\n' > dirA/plain_file
ln -s "$t/dirB" "$t/dirB_link"

(cd "$t/dirA" && run "$nos" checkpoint "$t/cwd_im" --wait-stdin "$t/cwd.ready" -- "$t/cwd_bin" "$t/cwd.ready")
meta_before=$(cksum "$t/cwd_im/meta.bin")
pages_before=$(cksum "$t/cwd_im/pages.bin")

check_cwd_out() {
    local out=$1 expect_dir=$2 expect_read=$3 tag=$4
    cat "$out"
    grep -qx "cwd before=$t/dirA after=$expect_dir read=$expect_read input=$tag" "$out"
    [[ -f "$expect_dir/out-$tag.txt" ]]
    grep -qx "$tag:$expect_read:$expect_dir" "$expect_dir/out-$tag.txt"
}

# Default restore (no flag) from another directory still hits dirA.
(cd "$t/dirC" && printf 'default\n' | restore "$t/cwd_im") > cwd_default.out
check_cwd_out cwd_default.out "$t/dirA" from-dirA default
[[ ! -e "$t/dirC/out-default.txt" ]]

# --cwd <abs>, --cwd <rel>, --cwd=<abs>, and symlink --cwd all hit dirB.
printf 'abs\n' | restore "$t/cwd_im" --cwd "$t/dirB" > cwd_abs.out
check_cwd_out cwd_abs.out "$t/dirB" from-dirB abs
[[ ! -e "$t/dirA/out-abs.txt" ]]

printf 'rel\n' | restore "$t/cwd_im" --cwd dirB > cwd_rel.out
check_cwd_out cwd_rel.out "$t/dirB" from-dirB rel

printf 'eq\n' | restore "$t/cwd_im" --cwd="$t/dirB" > cwd_eq.out
check_cwd_out cwd_eq.out "$t/dirB" from-dirB eq

printf 'sym\n' | restore "$t/cwd_im" --cwd "$t/dirB_link" > cwd_sym.out
check_cwd_out cwd_sym.out "$t/dirB" from-dirB sym

# --inherit-cwd hits caller's cwd (dirC).
(cd "$t/dirC" && printf 'inherit\n' | restore "$t/cwd_im" --inherit-cwd) > cwd_inherit.out
check_cwd_out cwd_inherit.out "$t/dirC" from-dirC inherit
[[ ! -e "$t/dirA/out-inherit.txt" ]]

# Concurrent restores of the same image into different directories.
(printf 'parB\n' | restore "$t/cwd_im" --cwd "$t/dirB" > cwd_parB.out) & p1=$!
(cd "$t/dirC" && printf 'parC\n' | restore "$t/cwd_im" --inherit-cwd > "$t/cwd_parC.out") & p2=$!
wait "$p1" "$p2"
check_cwd_out cwd_parB.out "$t/dirB" from-dirB parB
check_cwd_out cwd_parC.out "$t/dirC" from-dirC parC

# Persisted image files on disk must remain untouched.
[[ $(cksum "$t/cwd_im/meta.bin") == "$meta_before" ]]
[[ $(cksum "$t/cwd_im/pages.bin") == "$pages_before" ]]

cwd_fail() {
    local expect_pat=$1
    shift
    local rc=0
    restore "$@" </dev/null >cwd_err.out 2>cwd_err.err || rc=$?
    [[ $rc == 42 ]]
    grep -q "$expect_pat" cwd_err.err || { cat cwd_err.err; return 1; }
}
cwd_fail "No such file or directory" "$t/cwd_im" --cwd "$t/nonexistent_dir_xyz"
cwd_fail "Not a directory" "$t/cwd_im" --cwd "$t/dirA/plain_file"
cwd_fail "must not be empty" "$t/cwd_im" --cwd ""
cwd_fail "must not be empty" "$t/cwd_im" --cwd=
cwd_fail "cannot combine" "$t/cwd_im" --cwd "$t/dirB" --inherit-cwd
cwd_fail "cannot combine" "$t/cwd_im" --inherit-cwd --cwd "$t/dirB"
cwd_fail "unknown or incomplete option" "$t/cwd_im" --cwd
long_path="/$(printf 'a%.0s' {1..4096})"
cwd_fail "exceeds maximum length" "$t/cwd_im" --cwd "$long_path"
cwd_fail "exceeds maximum length" "$t/cwd_im" --cwd="$long_path"

# Also verify freestanding blob.cpp SYS_chdir failure when h.cwd vanished,
# and that --cwd rescues restoring the same image into dirB.
(cd "$t/dirGone" && run "$nos" checkpoint "$t/cwd_gone_im" --wait-stdin "$t/cwd_gone.ready" -- "$t/cwd_bin" "$t/cwd_gone.ready")
rmdir "$t/dirGone"
cwd_fail "mcj-nos: restore: chdir" "$t/cwd_gone_im"
printf 'rescued\n' | restore "$t/cwd_gone_im" --cwd "$t/dirB" > cwd_rescued.out
grep -qx "cwd before=$t/dirGone after=$t/dirB read=from-dirB input=rescued" cwd_rescued.out
[[ -f "$t/dirB/out-rescued.txt" ]]

# FR-36: Piggyback checkpoint (--stdin-file >128 KiB), restore-then-checkpoint chaining on JDK 17,
# and --forbid-prefix rejection of mutable FDs.
mkdir -p "$t/chain-cls" "$t/mutable-dir"
printf 'mutable-content\n' > "$t/mutable-dir/R.jar"
run "$jdk/bin/javac" -J-XX:-UsePerfData -d "$t/chain-cls" "$here/ChainJvm.java"
echo chain-k1 > "$t/chain.k1"
echo chain-k2 > "$t/chain.k2"
{
    printf 'TAG=hop1\n'
    printf 'READY=%s\n' "$t/chain1.ready"
    # >128 KiB padding to exercise non-blocking pipe feeding beyond 64 KiB pipe buffer.
    for _ in $(seq 1 160); do printf 'PAD=%01020d\n' 0; done
    printf 'END\n'
} > "$t/chain1.req"

# Hop 1: cold JVM piggyback checkpoint
run "$nos" checkpoint "$t/chain_im1" \
    --wait-stdin "$t/chain1.ready" \
    --stdin-file "$t/chain1.req" \
    --key-file "$t/chain.k1" \
    --forbid-prefix "$t/mutable-dir" \
    -- "$jdk/bin/java" -Xmx256m -XX:+UseParallelGC -XX:ActiveProcessorCount=4 \
    -XX:-UsePerfData -XX:+DisableAttachMechanism -cp "$t/chain-cls" ChainJvm \
    > "$t/chain1.out"
cat "$t/chain1.out"
grep -q "CHAIN step=1 .* history=hop1 pad=163840" "$t/chain1.out"
[[ -d "$t/chain_im1" ]]

# Hop 2: restore-then-checkpoint chaining (restore chain_im1 -> run hop2 -> checkpoint chain_im2)
{
    printf 'TAG=hop2\n'
    printf 'READY=%s\n' "$t/chain2.ready"
    printf 'END\n'
} > "$t/chain2.req"
run "$nos" checkpoint "$t/chain_im2" \
    --wait-stdin "$t/chain2.ready" \
    --stdin-file "$t/chain2.req" \
    --key-file "$t/chain.k2" \
    --forbid-prefix "$t/mutable-dir" \
    -- "$nos" restore "$t/chain_im1" --key-file "$t/chain.k1" \
    > "$t/chain2.out"
cat "$t/chain2.out"
grep -q "CHAIN step=2 .* history=hop1->hop2 pad=0" "$t/chain2.out"
[[ -d "$t/chain_im2" ]]

# Hop 3: parallel normal restores from chain_im2
printf 'TAG=finalA\nEND\n' | restore "$t/chain_im2" --key-file "$t/chain.k2" > "$t/chain3a.out" & p1=$!
printf 'TAG=finalB\nEND\n' | restore "$t/chain_im2" --key-file "$t/chain.k2" > "$t/chain3b.out" & p2=$!
wait "$p1" "$p2"
cat "$t/chain3a.out" "$t/chain3b.out"
grep -q "CHAIN step=3 .* history=hop1->hop2->finalA pad=0" "$t/chain3a.out"
grep -q "CHAIN step=3 .* history=hop1->hop2->finalB pad=0" "$t/chain3b.out"
pid1=$(awk '{print $3}' "$t/chain1.out")
pid2=$(awk '{print $3}' "$t/chain2.out")
pid3a=$(awk '{print $3}' "$t/chain3a.out")
pid3b=$(awk '{print $3}' "$t/chain3b.out")
[[ "$pid1" != "$pid2" && "$pid2" != "$pid3a" && "$pid3a" != "$pid3b" ]]

# --forbid-prefix must reject a checkpoint holding an open FD under mutable-dir
{
    printf 'TAG=leak\n'
    printf 'READY=%s\n' "$t/chain_leak.ready"
    printf 'LEAK=%s\n' "$t/mutable-dir/R.jar"
    printf 'END\n'
} > "$t/chain_leak.req"
leak_rc=0
run "$nos" checkpoint "$t/chain_im_leak" \
    --wait-stdin "$t/chain_leak.ready" \
    --stdin-file "$t/chain_leak.req" \
    --key-file "$t/chain.k2" \
    --forbid-prefix "$t/mutable-dir" \
    -- "$nos" restore "$t/chain_im1" --key-file "$t/chain.k1" \
    > "$t/chain_leak.out" 2> "$t/chain_leak.err" || leak_rc=$?
[[ "$leak_rc" == 1 && ! -e "$t/chain_im_leak" ]]
grep -q "CHAIN step=2 .* history=hop1->leak" "$t/chain_leak.out"
grep -q "forbidden mutable file in checkpoint: $t/mutable-dir/R.jar" "$t/chain_leak.err"

# FR-45: Default LC_ALL=C.UTF-8 (avoiding mutable locale-archive), --keep-locale,
# and exact mismatched backing-file diagnostics with exit code 42.
check_no_locale_archive() {
    python3 - "$1" <<'PY'
import struct, sys
data = open(sys.argv[1], "rb").read()
assert data[:8] == b"MCJNOS\x00\x03", data[:8]
_, n_files, _, _ = struct.unpack_from("<iiii", data, 200)
paths = [data[6504 + i * 4160:6504 + i * 4160 + 4096].split(b"\x00", 1)[0].decode("utf-8", "replace")
         for i in range(n_files)]
bad = [p for p in paths if "locale-archive" in p]
assert not bad, f"unexpected locale-archive in {sys.argv[1]}: {bad}"
PY
}
check_no_locale_archive "$t/jvm/meta.bin"

cat > "$t/loc.c" <<'EOF'
#include <assert.h>
#include <fcntl.h>
#include <langinfo.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
int main(int argc, char **argv) {
    assert(argc == 2);
    setlocale(LC_ALL, "");
    assert(!close(open(argv[1], O_WRONLY | O_EXCL | O_CREAT, 0600)));
    char buf[16];
    assert(fgets(buf, sizeof buf, stdin));
    const char *lc = getenv("LC_ALL");
    const char *lp = getenv("LOCPATH");
    const char *cs = nl_langinfo(CODESET);
    printf("LC_ALL=%s CODESET=%s LOCPATH=%s\n", lc ? lc : "UNSET", cs ? cs : "UNSET", lp ? lp : "UNSET");
    return 0;
}
EOF
cc -Wall -Werror -O2 -o "$t/loc_bin" "$t/loc.c"

# Default with unset LC_ALL -> C.UTF-8, UTF-8 codeset, no locale-archive.
run "$nos" checkpoint "$t/loc_unset" --wait-stdin "$t/loc_unset.ready" -- "$t/loc_bin" "$t/loc_unset.ready"
printf 'x\n' | restore "$t/loc_unset" > "$t/loc_unset.out"
cat "$t/loc_unset.out"
grep -q "^LC_ALL=C.UTF-8 CODESET=UTF-8 " "$t/loc_unset.out"
check_no_locale_archive "$t/loc_unset/meta.bin"

# Default overrides caller LC_ALL=en_US.UTF-8 / LANG=en_US.UTF-8 -> C.UTF-8, no locale-archive.
run LANG=en_US.UTF-8 LC_ALL=en_US.UTF-8 "$nos" checkpoint "$t/loc_override" \
    --wait-stdin "$t/loc_override.ready" -- "$t/loc_bin" "$t/loc_override.ready"
printf 'x\n' | restore "$t/loc_override" > "$t/loc_override.out"
cat "$t/loc_override.out"
grep -q "^LC_ALL=C.UTF-8 CODESET=UTF-8 " "$t/loc_override.out"
check_no_locale_archive "$t/loc_override/meta.bin"

# Empty LOCPATH is treated as unset; non-empty custom LOCPATH is preserved.
if [[ -d /usr/lib/locale/C.utf8 || -d /usr/lib/locale/C.UTF-8 ]]; then
    run LOCPATH= "$nos" checkpoint "$t/loc_empty_lp" \
        --wait-stdin "$t/loc_empty_lp.ready" -- "$t/loc_bin" "$t/loc_empty_lp.ready"
    printf 'x\n' | restore "$t/loc_empty_lp" > "$t/loc_empty_lp.out"
    grep -qx "LC_ALL=C.UTF-8 CODESET=UTF-8 LOCPATH=/usr/lib/locale" "$t/loc_empty_lp.out"
fi
run LOCPATH=/tmp/custom-locpath "$nos" checkpoint "$t/loc_custom_lp" \
    --wait-stdin "$t/loc_custom_lp.ready" -- "$t/loc_bin" "$t/loc_custom_lp.ready"
printf 'x\n' | restore "$t/loc_custom_lp" > "$t/loc_custom_lp.out"
grep -q " LOCPATH=/tmp/custom-locpath$" "$t/loc_custom_lp.out"

# --keep-locale preserves both unset and explicit caller LC_ALL.
run "$nos" checkpoint "$t/loc_keep_unset" --keep-locale \
    --wait-stdin "$t/loc_keep_unset.ready" -- "$t/loc_bin" "$t/loc_keep_unset.ready"
printf 'x\n' | restore "$t/loc_keep_unset" > "$t/loc_keep_unset.out"
grep -q "^LC_ALL=UNSET " "$t/loc_keep_unset.out"

run LC_ALL=en_US.UTF-8 "$nos" checkpoint "$t/loc_keep_set" --keep-locale \
    --wait-stdin "$t/loc_keep_set.ready" -- "$t/loc_bin" "$t/loc_keep_set.ready"
printf 'x\n' | restore "$t/loc_keep_set" > "$t/loc_keep_set.out"
grep -q "^LC_ALL=en_US.UTF-8 " "$t/loc_keep_set.out"

# --keep-locale is checkpoint-only.
cwd_fail "unknown or incomplete option" "$t/loc_unset" --keep-locale

# JVM checkpoint under caller LANG/LC_ALL=en_US.UTF-8 still omits locale-archive.
run LANG=en_US.UTF-8 LC_ALL=en_US.UTF-8 "$nos" checkpoint "$t/jvm_loc" \
    --wait-stdin "$t/jvm_loc.ready" -- "$jdk/bin/java" -Xmx256m \
    -XX:+UseParallelGC -XX:ActiveProcessorCount=4 -XX:-UsePerfData \
    -XX:+DisableAttachMechanism -cp . Hello "$t/jvm_loc.ready"
check_no_locale_archive "$t/jvm_loc/meta.bin"
printf 'utf8-ok\n' | restore "$t/jvm_loc" > "$t/jvm_loc.out"
grep -q "input=utf8-ok" "$t/jvm_loc.out"

# Exact mismatched backing-file diagnostic + exit 42 (mtime, size, inode, missing, mapped binary).
mkdir -p "$t/fr45"
cp -p "$t/basic" "$t/fr45/basic"
printf abc > "$t/fr45/data"
(cd "$t/fr45" && run SNAP=yes "$nos" checkpoint "$t/fr45/im" --wait-stdin "$t/fr45/ready" -- ./basic "$t/fr45/ready")

expect_stale_file() {
    local expect_path=$1 expect_reason=$2
    local rc=0
    restore "$t/fr45/im" </dev/null >"$t/fr45.out" 2>"$t/fr45.err" || rc=$?
    [[ $rc == 42 ]] || { echo "FAIL: expected rc=42, got $rc"; cat "$t/fr45.err"; return 1; }
    grep -Fq "mcj-nos: stale backing file: $expect_path (" "$t/fr45.err" || { cat "$t/fr45.err"; return 1; }
    grep -Fq "$expect_reason" "$t/fr45.err" || { cat "$t/fr45.err"; return 1; }
}

touch -r "$t/fr45/data" "$t/fr45/data.ts"
touch -d @1234 "$t/fr45/data"
expect_stale_file "$t/fr45/data" "mtime"

touch -r "$t/fr45/data.ts" "$t/fr45/data"
printf abcd > "$t/fr45/data"
expect_stale_file "$t/fr45/data" "size"

touch -r "$t/fr45/basic" "$t/fr45/basic.ts"
printf abc > "$t/fr45/data"
touch -r "$t/fr45/data.ts" "$t/fr45/data"
touch -d @1234 "$t/fr45/basic"
expect_stale_file "$t/fr45/basic" "mtime"
touch -r "$t/fr45/basic.ts" "$t/fr45/basic"

printf abc > "$t/fr45/data.new"
mv "$t/fr45/data.new" "$t/fr45/data"
expect_stale_file "$t/fr45/data" "inode"

rm -f "$t/fr45/data"
expect_stale_file "$t/fr45/data" "No such file or directory"

echo 'mcj-nos PASS'
