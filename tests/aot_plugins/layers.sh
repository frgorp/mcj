#!/usr/bin/env bash
# Trusted Linux plugins: JAR bundles, sibling and ancestor scopes, and raw classes.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
mcj=$(realpath "${MCJ:-$root/build/mcj}")
export MCJ_RUNTIME_DIR=${MCJ_RUNTIME_DIR:-$root/src/native/runtime}
work=$(mktemp -d "${TMPDIR:-/tmp}/mcj-plugins.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
export MCJ_CACHE_DIR=${MCJ_CACHE_DIR:-$work/cache}
export MCJ_PLUGIN_CACHE=$work/plugins
cd "$work"
mkdir -p classes host bytes META-INF/services
javac --release 17 -d host "$here/Layers.java"
jar cfe host.jar Layers -C host .
cat > Entry.java <<'JAVA'
public class Entry implements Layers.Job {
    public static int value() { return 17; }
    public int call() { return new Dep().call() + 1; }
}
JAVA
cat > Dep.java <<'JAVA'
public class Dep implements Layers.Job {
    public int call() { return Entry.value(); }
}
JAVA
echo Dep > 'META-INF/services/Layers$Job'
echo 'public class Base { public int k = 23; public int get() { return k; } }' > Base.java
echo 'public class Raw extends Base implements Layers.Job { public int call() { return k + super.get(); } }' > Raw.java
echo 'public class Derived extends Base implements Layers.Job { public int call() { return k + super.get() + Helper.n(); } }' > Derived.java
echo 'public class Tail extends Derived { public int call() { return super.call() + 1; } }' > Tail.java
echo 'class Helper { static int n() { return 3; } }' > Helper.java
javac --release 17 -cp host -d classes ./*.java
cp classes/{Raw,Base}.class bytes/
jar cf entry.jar -C classes Entry.class
jar cf dep.jar -C classes Dep.class -C . META-INF/services
jar cf parent.jar -C classes Base.class
jar cf left.jar -C classes Derived.class -C classes Helper.class
jar cf tail.jar -C classes Tail.class
echo 'class Helper { static int n() { return 5; } }' > Helper.java
javac --release 17 -d classes Helper.java
jar cf right.jar -C classes Derived.class -C classes Helper.class
java -jar host.jar | grep -x LAYERS_OK
if "$mcj" aot -o sealed host.jar >sealed.log 2>&1; then echo 'sealed defineClass succeeded' >&2; exit 1; fi
grep -q defineClass sealed.log
"$mcj" aot --open-world -j16 -O1 -o run host.jar
for opt in 1 1 3; do MCJ_PLUGIN_OPT=$opt ./run --mcj-gc-arena=4M check-late-add | grep -x LAYERS_OK; done
