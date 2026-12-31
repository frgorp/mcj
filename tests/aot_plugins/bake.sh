#!/usr/bin/env bash
# Sealed hosts: use only precompiled classes and per-URL service descriptors.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
t=$(mktemp -d "${TMPDIR:-/tmp}/mcj-bake.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export MCJ_CACHE_DIR=${MCJ_CACHE_DIR:-$t/cache}
export MCJ_PLUGIN_CACHE=$t/plugin-cache
mkdir -p "$t"/{host,real,other}/META-INF/services
cat >"$t/Host.java" <<'JAVA'
package bake;
import java.io.File;
import java.net.URL;
import java.net.URLClassLoader;
import java.util.ServiceLoader;
public class Host {
    public interface Api { String value(); }
    public static void main(String[] args) throws Exception {
        URLClassLoader urls = new URLClassLoader(new URL[]{new File(args[0]).toURI().toURL()});
        ClassLoader cl = urls;
        try {
            if (args[1].equals("services")) {
                for (Api p : ServiceLoader.load(Api.class, cl)) System.out.println(p.value());
            } else if (args[1].equals("forName")) {
                System.out.println(Class.forName(args[2], false, cl).getName());
            } else {
                Class<?> c = cl.loadClass(args[2]);
                if (c != urls.loadClass(args[2])) throw new AssertionError();
                System.out.println(((Api)c.getDeclaredConstructor().newInstance()).value());
            }
        } catch (Exception e) {
            System.out.println(e.getClass().getName() + ": " + e.getMessage());
        }
    }
}
JAVA
cat >"$t/Services.java" <<'JAVA'
package bake;
import java.util.ServiceLoader;
public class Services {
    public static void main(String[] args) throws Exception {
        for (Object p : ServiceLoader.load(Class.forName(args[0]))) System.out.println(p.getClass().getName());
    }
}
class Dormant {
    public static void main(String[] args) { System.out.println("no plugins"); }
    static ClassLoader unused() { return new java.net.URLClassLoader(new java.net.URL[0]); }
}
JAVA
javac --release 17 -d "$t/host" "$t/Host.java" "$t/Services.java"
jar cfe "$t/hostapp.jar" bake.Host -C "$t/host" .
for pair in real:Real real:Extra other:Other; do
    jar=${pair%:*}; cls=${pair#*:}
    cat >"$t/$cls.java" <<JAVA
package bake;
public class $cls implements Host.Api {
    public String value() { return "$cls"; }
}
JAVA
    javac --release 17 -cp "$t/host" -d "$t/$jar" "$t/$cls.java"
done
# Extra is *not* registered: retained for URL-based requests only.
printf 'bake.Real # comment\nbake.Real\n' >"$t/real/META-INF/services/bake.Host\$Api"
printf 'bake.Other\n' >"$t/other/META-INF/services/bake.Host\$Api"
jar cf "$t/real.jar" -C "$t/real" .
jar cf "$t/other.jar" -C "$t/other" .
cp "$t/real.jar" "$t/moved.jar"
cp "$t/real.jar" "$t/changed.jar"
printf x >>"$t/changed.jar"

build() { "$mcj" aot -O1 -j8 "$t/hostapp.jar" "$t/real.jar" "$@"; }
check() {
    local expected=$1 actual
    shift
    # Neither compiler nor linker available to the running host.
    actual=$(PATH=/nonexistent "$t/host-bin" "$@")
    if [[ $actual != "$expected" ]]; then
        echo "FAIL: $* expected '$expected', got '$actual'" >&2
        exit 1
    fi
}
build --shake-methods -o "$t/host-bin"
for input in hostapp real; do
    digest=$(sha256sum "$t/$input.jar")
    grep -aFq "${digest%% *}" "$t/host-bin"
done
check Real "$t/real.jar" services
check Extra "$t/moved.jar" load bake.Extra
check bake.Real "$t/real.jar" forName bake.Real
for op in load services forName; do
    check "java.lang.ClassNotFoundException: JAR not baked into sealed executable: file://$t/changed.jar" \
        "$t/changed.jar" "$op" bake.Real
done
build --no-shake-methods "$t/other.jar" -o "$t/host-bin"
check Real "$t/real.jar" services
check Other "$t/other.jar" services
check 'java.lang.ClassNotFoundException: bake.Real' "$t/other.jar" load bake.Real
# Service-only host discovers the interface by name, not through an RTA-visible class literal.
build --main bake.Services --shake-methods -o "$t/host-bin"
check bake.Real 'bake.Host$Api'
build --all-classes --no-resources -o "$t/host-bin"
check Real "$t/real.jar" services
build --no-bake-plugins --emit-llvm -o "$t/optout.ll"
build --main bake.Dormant --shake-methods --emit-llvm -o "$t/dormant.ll"
if grep -q mcj_baked_plugins "$t/optout.ll" "$t/dormant.ll" || [[ -e $MCJ_PLUGIN_CACHE ]]; then
    echo 'FAIL: baking opt-out or compiler-free runtime' >&2
    exit 1
fi
echo 'PASS: sealed baked plugins'
