#!/usr/bin/env bash
# Host package filtering: extending a public API also opens its internal bases,
# but unrelated classes (including similarly named packages) remain sealed.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
jdk=${JAVA_HOME:+$JAVA_HOME/bin/}
t=$(mktemp -d "${TMPDIR:-/tmp}/mcj-aot-scope.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export MCJ_CACHE_DIR=${MCJ_CACHE_DIR:-$t/cache} MCJ_PLUGIN_CACHE=$t/plugins
mkdir -p "$t"/{classes,ext}

cat >"$t/Base.java" <<'JAVA'
package internal;
public class Base { public int answer() { return 4; } }
JAVA
cat >"$t/Api.java" <<'JAVA'
package exposed.api.sub;
public class Api extends internal.Base {
    private int i = 17;
    public final int frozen() { return i; }
    public int answer() { return 3; }
}
JAVA
cat >"$t/Internal.java" <<'JAVA'
package exposed.api2;
public class Internal { public int locked() { return 5; } }
JAVA
cat >"$t/Host.java" <<'JAVA'
import exposed.api.sub.Api;
import exposed.api2.Internal;
import java.io.File;
import java.net.URL;
import java.net.URLClassLoader;
public class Host {
    static int base(Object o) {
        return o instanceof internal.Base ? ((internal.Base) o).answer() : -1;
    }
    static int call(Api a) { return a.answer() + a.frozen(); }
    static int locked(Internal i) { return i.locked(); }
    @SuppressWarnings("deprecation")
    public static void main(String[] args) throws Exception {
        URLClassLoader cl = new URLClassLoader(new URL[]{new File(args[0]).toURI().toURL()});
        Api obj = (Api) cl.loadClass("ext.Plug").newInstance();
        System.out.println(base(obj));
        System.out.println(call(obj));
        System.out.println(locked(new Internal()));
    }
}
JAVA
cat >"$t/Plug.java" <<'JAVA'
package ext;
public class Plug extends exposed.api.sub.Api { public int answer() { return 7; } }
JAVA
cat >"$t/Bad.java" <<'JAVA'
package ext;
public class Bad extends exposed.api2.Internal { public int locked() { return -1; } }
JAVA
"${jdk}javac" --release 17 -d "$t/classes" "$t"/{Base,Api,Internal,Host}.java
"${jdk}javac" --release 17 -cp "$t/classes" -d "$t/ext" "$t"/{Plug,Bad}.java
"${jdk}jar" cf "$t/plugin.jar" -C "$t/ext" ext/Plug.class
"${jdk}jar" cf "$t/bad.jar" -C "$t/ext" ext/Bad.class

"$mcj" aot --open-world --open-pkg exposed.api --open-pkg unrelated --keep-ir \
    -j8 -O3 --main Host -o "$t/host" "$t/classes"
"$t/host" "$t/plugin.jar" >"$t/out"
diff -u <(printf '7\n24\n5\n') "$t/out"
grep -q "@vdisp__answer__" "$t/host.mcj_ir/"*.ll
if grep -E '@vdisp__(locked|frozen)__' "$t/host.mcj_ir/"*.ll; then
    echo 'FAIL: sealed or final call not devirtualized' >&2
    exit 1
fi
if "$mcj" aot -j8 --shared --plugin-host "$t/host.mcjhost" -o "$t/bad.so" "$t/bad.jar" >"$t/log" 2>&1; then
    echo 'FAIL: subclassed a sealed host type' >&2
    exit 1
fi
grep -Ei 'sealed|not open' "$t/log" || { cat "$t/log" >&2; exit 1; }
echo 'PASS: scoped plugin dispatch'
