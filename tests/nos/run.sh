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
echo 'mcj-nos PASS'
