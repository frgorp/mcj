#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
t=$(mktemp -d "${TMPDIR:-/tmp}/mcj-proxy.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
javac --release 17 -d "$t/classes" "$root/tests/aot_plugins/proxy/ProxyTest.java"
java -cp "$t/classes" ProxyTest > "$t/reference"
for world in sealed open; do
    opts=()
    if [[ $world == open ]]; then opts+=(--allow-plugins); fi
    for gc in stw none; do
        echo "Proxy: $world / $gc"
        nice -n19 "$mcj" aot -O1 -j8 --gc="$gc" "${opts[@]}" --main ProxyTest "$t/classes" -o "$t/test"
        "$t/test" --mcj-gc-arena=256K > "$t/output"
        diff -u "$t/reference" "$t/output"
    done
done
