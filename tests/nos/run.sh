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

echo 'mcj-nos PASS'
