#!/usr/bin/env bash
# Explicitly sealed plugins: retain service providers, not entire archives.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
t=$(mktemp -d "${TMPDIR:-/tmp}/mcj-seal.XXXXXXXX")
trap 'rm -rf "$t"' EXIT
export MCJ_CACHE_DIR=${MCJ_CACHE_DIR:-$t/cache}
export MCJ_PLUGIN_CACHE=$t/plugin-cache
mkdir -p "$t"/{a,b,other}/META-INF/services
cat >"$t/Plugin.java" <<'JAVA'
package com.example;
public interface Plugin { String value(); }
JAVA
cat >"$t/Host.java" <<'JAVA'
package com.example;
import java.io.File;
import java.io.InputStream;
import java.net.URL;
import java.net.URLClassLoader;
import java.util.ServiceLoader;
public class Host {
    public interface Injected {}
    static void show(ServiceLoader<Plugin> plugins) {
        for (Plugin p : plugins) System.out.println(p.value());
    }
    public static void main(String[] args) throws Exception {
        if (args.length == 0) {
            ClassLoader platform = ClassLoader.getPlatformClassLoader();
            if (platform == null || platform != ClassLoader.getSystemClassLoader())
                throw new AssertionError("unexpected platform loader");
            show(ServiceLoader.load(Plugin.class));
            show(ServiceLoader.load(Plugin.class, platform));
            show(ServiceLoader.loadInstalled(Plugin.class));
            System.out.println(ServiceLoader.load(Plugin.class).findFirst().get().value());
            return;
        }
        URLClassLoader urls = new URLClassLoader(new URL[]{new File(args[0]).toURI().toURL()},
                                                 ClassLoader.getPlatformClassLoader());
        try {
            if (args[1].equals("services")) {
                show(ServiceLoader.load(Plugin.class, urls));
            } else if (args[1].equals("stream")) {
                var plugins = ServiceLoader.load(Plugin.class, urls);
                for (Class<?> c : plugins.stream().map(ServiceLoader.Provider::type).toList())
                    System.out.println(c.getName());
                for (Plugin p : plugins.stream().map(ServiceLoader.Provider::get).toList())
                    System.out.println(p.value());
                var injected = ServiceLoader.load(Injected.class, urls).stream()
                        .map(ServiceLoader.Provider::type).findFirst().get();
                var ctors = injected.getDeclaredConstructors();
                if (ctors.length != 2) throw new AssertionError("missing constructor");
                for (var ctor : ctors) {
                    var parameter = ctor.getParameters()[0];
                    if (parameter.getAnnotations().length != 0 || parameter.getAnnotation(Deprecated.class) != null)
                        throw new AssertionError("unexpected annotations");
                    if (parameter.getType() == String.class) {
                        System.out.println(parameter.getName());
                        System.out.println(ctor.newInstance("injected"));
                    }
                }
            } else if (args[1].equals("enumerate")) {
                var resources = urls.getResources("META-INF/services/com.example.Plugin");
                System.out.println(resources.hasMoreElements() && resources.nextElement() != null
                        && !resources.hasMoreElements());
            } else if (args[1].equals("resource")) {
                InputStream in = urls.getResourceAsStream("META-INF/services/com.example.Plugin");
                String text = new String(in.readAllBytes());
                in.close();
                System.out.println(text.contains(args[2]) && !text.contains(args[3]));
            } else if (args[1].equals("forName")) {
                System.out.println(Class.forName(args[2], true, urls).getName());
            } else {
                System.out.println(urls.loadClass(args[2]).getName());
            }
        } catch (ClassNotFoundException e) {
            System.out.println(e.getClass().getName() + ": " + e.getMessage());
        }
    }
}
JAVA
javac --release 17 -d "$t/host" "$t/Plugin.java" "$t/Host.java"
jar cf "$t/host.jar" -C "$t/host" .
cat >"$t/Zebra.java" <<'JAVA'
package com.example;
public class Zebra implements Plugin {
    private final Helper helper = new Helper();
    public String value() { return helper.value(); }
}
class Helper { String value() { return "Zebra"; } }
JAVA
for cls in Alpha Unregistered Middle Other; do
    cat >"$t/$cls.java" <<JAVA
package com.example;
public class $cls implements Plugin {
    public String value() { return "$cls"; }
}
JAVA
done
cat >"$t/NeedsArgs.java" <<'JAVA'
package com.example;
public class NeedsArgs implements Host.Injected {
    private final String s;
    public NeedsArgs(String s) { this.s = s; }
    public NeedsArgs(int n) { this.s = "unexpected"; }
    public String toString() { return s; }
}
JAVA
javac --release 17 -cp "$t/host" -d "$t/a" "$t"/{Zebra,Alpha,Unregistered,NeedsArgs}.java
printf 'com.example.NeedsArgs\n' >"$t/a/META-INF/services/com.example.Host\$Injected"
javac --release 17 -cp "$t/host" -d "$t/b" "$t/Middle.java"
javac --release 17 -cp "$t/host" -d "$t/other" "$t/Other.java"
# Deliberately non-alphabetical, with duplicates within and across JARs.
service=META-INF/services/com.example.Plugin
printf '# providers\n\n  com.example.Zebra # first\ncom.example.Alpha\ncom.example.Zebra\n' >"$t/a/$service"
printf 'com.example.Middle\ncom.example.Alpha\n' >"$t/b/$service"
printf 'com.example.Other\n' >"$t/other/$service"
for name in a b other; do jar cf "$t/$name.jar" -C "$t/$name" .; done

build() {
    "$mcj" aot -O1 -j8 --shake-methods --main com.example.Host "$t/host.jar" \
        --seal-plugins "$t/a.jar" --seal-plugins "$t/b.jar" "$@"
}
build --keep-ir -o "$t/app"
build --no-resources --no-shake-methods -o "$t/minimal"
for flag in --open-world --no-bake-plugins --bake-plugins; do
    if build "$flag" -o "$t/bad" 2>"$t/err" || ! grep -q -- '--seal-plugins' "$t/err"; then
        echo "FAIL: expected conflict diagnostic for $flag" >&2
        exit 1
    fi
done
# Check actual class metadata, not strings in a plugin index.
grep -q 'Zebra = global %McjClassInfo' "$t/app.mcj_ir/"*.ll
if grep -q 'Unregistered = global %McjClassInfo' "$t/app.mcj_ir/"*.ll; then
    echo 'FAIL: sealed JAR retained an unregistered plugin' >&2
    exit 1
fi
for name in a b; do
    digest=$(sha256sum "$t/$name.jar")
    grep -aFq "${digest%% *}" "$t/app"
    mv "$t/$name.jar" "$t/moved-$name.jar"
done
check() {
    local expected=$1 actual
    shift
    actual=$(PATH=/nonexistent "$@")
    if [[ $actual != "$expected" ]]; then
        echo "FAIL: $* expected '$expected', got '$actual'" >&2
        exit 1
    fi
}
all=$'Zebra\nAlpha\nMiddle\n'
for app in "$t/app" "$t/minimal"; do
    check "$all$all${all}Zebra" "$app"
    check $'Zebra\nAlpha' "$app" "$t/moved-a.jar" services
    check true "$app" "$t/moved-a.jar" resource com.example.Zebra com.example.Middle
    check true "$app" "$t/moved-a.jar" enumerate
    check $'com.example.Zebra\ncom.example.Alpha\nZebra\nAlpha\narg0\ninjected' "$app" "$t/moved-a.jar" stream
    check com.example.Middle "$app" "$t/moved-b.jar" load com.example.Middle
    check com.example.Zebra "$app" "$t/moved-a.jar" forName com.example.Zebra
done
for op in load forName services; do
    msg=$(PATH=/nonexistent "$t/app" "$t/other.jar" "$op" com.example.Other)
    if [[ $msg != java.lang.ClassNotFoundException:* || $msg != *--seal-plugins* ||
          ( $msg != *other.jar* && $msg != *com.example.Other* ) ]]; then
        echo "FAIL: missing unsealed JAR diagnostic for $op: $msg" >&2
        exit 1
    fi
done
[[ ! -e $MCJ_PLUGIN_CACHE ]]
# Minimal compiler module: no META-INF/services, only a Module.provides entry.
# This tests discovery without pulling in unrelated host-JDK native methods.
mkdir -p "$t/jdk/jmods" "$t/module/classes"
cat >"$t/module-info.java" <<'JAVA'
module jdk.compiler {
    exports com.sun.tools.javac.platform;
    provides com.sun.tools.javac.platform.PlatformProvider with com.sun.tools.javac.platform.JDKPlatformProvider;
}
JAVA
cat >"$t/PlatformProvider.java" <<'JAVA'
package com.sun.tools.javac.platform;
public interface PlatformProvider {}
JAVA
cat >"$t/JDKPlatformProvider.java" <<'JAVA'
package com.sun.tools.javac.platform;
public class JDKPlatformProvider implements PlatformProvider {}
JAVA
cat >"$t/ModuleProbe.java" <<'JAVA'
import java.util.ServiceLoader;
import com.sun.tools.javac.platform.PlatformProvider;
public class ModuleProbe {
    public static void main(String[] args) {
        for (PlatformProvider p : ServiceLoader.load(PlatformProvider.class))
            System.out.println(p.getClass().getName());
    }
}
JAVA
javac --release 17 -d "$t/module/classes" "$t"/{module-info,PlatformProvider,JDKPlatformProvider}.java
jar cf "$t/jdk/jmods/jdk.compiler.jmod" -C "$t/module" classes
javac --release 8 -cp "$t/module/classes" -d "$t/consumer" "$t/ModuleProbe.java"
"$mcj" aot -O1 -j8 --jdk-home "$t/jdk" --shake-methods --main ModuleProbe "$t/consumer" -o "$t/probe"
check com.sun.tools.javac.platform.JDKPlatformProvider "$t/probe"
echo 'PASS: sealed plugin services'
