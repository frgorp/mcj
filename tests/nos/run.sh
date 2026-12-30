#!/usr/bin/env bash
# Run only on a Linux x86-64 host with ptrace of own children enabled.
set -euo pipefail
ulimit -c 0
umask 077
here=$(cd "$(dirname "$0")" && pwd)
nos=$(realpath "${NOS:-$here/../../build/mcj-nos}")
t=$(mktemp -d "${TMPDIR:-/tmp}/nos.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
cd "$t"
run() { env -i PATH=/usr/bin:/bin HOME="$t" "$@"; }
restore() { run timeout 15 "$nos" restore "$@"; }
stale() {
    local result=0
    restore "$@" || result=$?
    [[ $result == 42 ]]
}

cc -Wall -Werror -static -O2 -o basic "$here/basic.c"
printf abc > data
echo v1 > key
run SNAP=yes "$nos" checkpoint im --key-file key --wait-sigstop -- ./basic
[[ $(stat -c %a im) == 700 && $(stat -c %a im/meta.bin) == 600 && $(stat -c %a im/pages.bin) == 600 ]]
for i in 1 2; do restore im --key-file key; done | tee result
[[ $(grep -c 'counter=42' result) == 2 && $(sort -u result | wc -l) == 2 ]]
echo v2 > key
stale im --key-file key
echo v1 > key
touch -r data timestamp
touch -d @1234 data
stale im --key-file key
touch -r timestamp data
touch -d @1234 basic
stale im --key-file key
truncate -s 4 im/meta.bin
stale im --key-file key
if run TEST_PIPE=yes "$nos" checkpoint bad --wait-sigstop -- ./basic; then exit 1; fi
[[ ! -e bad ]]
if run "$nos" checkpoint early -- /bin/false; then exit 1; fi
[[ ! -e early ]]
if run "$nos" checkpoint late --timeout-ms 30 -- /bin/sleep 10; then exit 1; fi
[[ ! -e late ]]

if grep -qw avx2 /proc/cpuinfo; then
    cc -Wall -Werror -O2 -mavx2 -pthread -o threads "$here/threads.c"
    run "$nos" checkpoint mt -- ./threads
    for i in 1 2; do restore mt; done
else
    echo 'SKIP threads (requires AVX2)'
fi

if [[ -z ${CRAC_JDK:-} ]]; then echo 'SKIP Java (set CRAC_JDK to upstream 17-crac+6)'; exit 0; fi
run "$CRAC_JDK/bin/javac" -d . "$here/Hello.java"
run "$nos" checkpoint jvm -- "$CRAC_JDK/bin/java" -Xmx256m -XX:+UseParallelGC \
    -XX:ActiveProcessorCount=4 -XX:CREngine=/bin/true -XX:-UsePerfData \
    -XX:CRaCCheckpointTo="$t/crac" -cp . Hello
hello() {
    run ZREQ="$1" timeout 15 "$nos" restore jvm | tee "$1"
    grep -q "env=$1 threads=3 bytes=52428800" "$1"
}
hello first
hello second
hello third & a=$!
hello fourth & b=$!
wait "$a"
wait "$b"
[[ $(awk '/^Hello /{print $2}' first second third fourth | sort -u | wc -l) == 4 ]]
echo 'mcj-nos PASS'
