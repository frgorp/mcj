#!/usr/bin/env bash
# A cache entry is one committed DSO/manifest pair. Reuse must not mix host
# versions, ordered input bundles, compiler versions or optimization levels.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
mcj=$(realpath "${MCJ:-$root/build/mcj}")
export MCJ_RUNTIME_DIR=${MCJ_RUNTIME_DIR:-$root/src/native/runtime}
work=$(mktemp -d "${TMPDIR:-/tmp}/mcj-plugin-cache.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
export MCJ_CACHE_DIR=${MCJ_CACHE_DIR:-$work/cache}
export MCJ_PLUGIN_CACHE=$work/plugins MCJ_PLUGIN_OPT=1
cd "$work"
cat > CacheHost.java <<'JAVA'
import java.net.*;
import java.io.File;
public class CacheHost {
    public interface Job { int run(); }
    public static int seed() { return 1; }
    public static void main(String[] args) throws Exception {
        URL[] jars = new URL[args.length];
        for (int i = 0; i < args.length; i++) jars[i] = new File(args[i]).toURI().toURL();
        Class<?> c = new URLClassLoader(jars).loadClass("Entry");
        System.out.println(((Job)c.getDeclaredConstructor().newInstance()).run());
    }
}
JAVA
echo 'public class Entry implements CacheHost.Job { public int run() { return CacheHost.seed(); } }' > Entry.java
echo 'class Other {}' > Other.java
javac --release 17 -d classes CacheHost.java Entry.java Other.java
jar cf a.jar -C classes Entry.class
jar cf b.jar -C classes Other.class
rm classes/Entry.class classes/Other.class
build() { "$1" aot -O1 -j8 --open-world --main CacheHost -o host classes; }
pairs() {
    local so=(plugins/*.so) manifests=(plugins/*.mcjhost)
    [[ ${#so[@]} == "$1" && ${#manifests[@]} == "$1" ]]
    for f in "${so[@]}"; do [[ -s $f && -s ${f%.so}.mcjhost ]]; done
}
build "$mcj"
pids=()
for i in 1 2 3; do ./host a.jar b.jar >"$i.out" & pids+=("$!"); done
for pid in "${pids[@]}"; do wait "$pid"; done
for i in 1 2 3; do grep -qx 1 "$i.out"; done
pairs 1
./host a.jar b.jar | grep -qx 1; pairs 1
./host b.jar a.jar | grep -qx 1; pairs 2
MCJ_PLUGIN_OPT=3 ./host a.jar b.jar | grep -qx 1; pairs 3
echo 'class Other { int value; }' > Other.java
javac --release 17 -d changed Other.java
jar cf b.jar -C changed Other.class
./host a.jar b.jar | grep -qx 1; pairs 4
sed -i 's/return 1;/return 2;/' CacheHost.java
javac --release 17 -d classes CacheHost.java
build "$mcj"
./host a.jar b.jar | grep -qx 2; pairs 5
# Use a second compiler binary with identical behavior but different bytes.
strip -o mcj-stripped "$mcj"
if ! cmp -s "$mcj" mcj-stripped; then
    build "$work/mcj-stripped"
    ./host a.jar b.jar | grep -qx 2; pairs 6
fi
echo 'PASS: cache publication, identity and invalidation'
