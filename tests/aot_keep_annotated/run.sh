#!/usr/bin/env bash
# End-to-end test for --keep-annotated <desc|name> (FR-56) under default
# --shake-methods (stw & none), --no-shake-methods, .dex input, and CLI checks.
# Overrides: MCJ, MCJ_RUNTIME_DIR, JAVA_HOME, MCJ_CLANG, MCJ_CACHE_DIR.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
export MCJ_RUNTIME_DIR=${MCJ_RUNTIME_DIR:-$root/src/native/runtime}
work=$(mktemp -d "${TMPDIR:-/tmp}/mcj-keep-anno.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
export MCJ_CACHE_DIR=${MCJ_CACHE_DIR:-$work/cache}

jdk=${JAVA_HOME:-}
if [[ -z $jdk || ! -x $jdk/bin/javac ]]; then
    jdk=$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")
fi
test -x "$jdk/bin/javac" || { echo "javac not found" >&2; exit 1; }
javac_cmd=(env -u _JAVA_OPTIONS -u JAVA_TOOL_OPTIONS "$jdk/bin/javac")
jar_cmd=(env -u _JAVA_OPTIONS -u JAVA_TOOL_OPTIONS "$jdk/bin/jar")

cc=${MCJ_CLANG:-}
if [[ -z $cc ]]; then
    for cand in /usr/lib/llvm-*/bin/clang; do
        [[ -x $cand ]] && cc=$cand
    done
fi
[[ -z $cc ]] && cc=$(command -v clang || command -v cc)
ar_bin=$(dirname "$cc")/llvm-ar
[[ -x $ar_bin ]] || ar_bin=$(command -v llvm-ar || command -v ar)

# 1. CLI validation (missing / empty / malformed must exit 2)
check_rc2() {
    set +e
    out=$("$@" 2>&1)
    rc=$?
    set -e
    if [[ $rc -ne 2 ]]; then
        echo "FAIL: expected exit 2, got $rc for [$*]: $out" >&2
        exit 1
    fi
}
check_rc2 "$mcj" aot --keep-annotated
check_rc2 "$mcj" aot --keep-annotated=
check_rc2 "$mcj" aot --keep-annotated '   '
check_rc2 "$mcj" aot --keep-annotated 'L;'
check_rc2 "$mcj" aot --keep-annotated 'a/b;'
check_rc2 "$mcj" aot --keep-annotated 'a//b'
check_rc2 "$mcj" aot --keep-annotated '/a/b'
check_rc2 "$mcj" aot --keep-annotated 'a/b/'
check_rc2 "$mcj" aot --keep-annotated -o
check_rc2 "$mcj" aot --keep-annotated=@ka.KeepClass
check_rc2 "$mcj" aot --keep-annotated='()V'
check_rc2 "$mcj" --keep-annotated
check_rc2 "$mcj" --keep-annotated=
"$mcj" --help | grep -q -- '--keep-annotated'
echo "CLI checks OK"

# 2. Build fixture sources:
#    - ka/KeepClass (CLASS retention = RuntimeInvisibleAnnotations)
#    - ka/KeepRuntime (RUNTIME retention = RuntimeVisibleAnnotations)
#    - ka/KeepWhole (CLASS retention, applied at class level)
#    - ka/Callbacks, ka/WholeKept, ka/Unrelated, ka/RefOnly, ka/FieldOnlyType -> libs.jar (-cp)
#    - ka/Main -> primary input (references only RefOnly.class, NOT Callbacks/WholeKept/Unrelated)
mkdir -p "$work/src/ka" "$work/cls_lib" "$work/cls_main" "$work/cls_dex_main" "$work/cls_dex_lib"

cat > "$work/src/ka/KeepClass.java" <<'EOF'
package ka;
import java.lang.annotation.*;
@Retention(RetentionPolicy.CLASS)
@Target({ElementType.TYPE, ElementType.METHOD, ElementType.CONSTRUCTOR, ElementType.FIELD})
public @interface KeepClass {}
EOF

cat > "$work/src/ka/KeepRuntime.java" <<'EOF'
package ka;
import java.lang.annotation.*;
@Retention(RetentionPolicy.RUNTIME)
@Target({ElementType.TYPE, ElementType.METHOD, ElementType.CONSTRUCTOR, ElementType.FIELD})
public @interface KeepRuntime {}
EOF

cat > "$work/src/ka/KeepWhole.java" <<'EOF'
package ka;
import java.lang.annotation.*;
@Retention(RetentionPolicy.CLASS)
@Target(ElementType.TYPE)
public @interface KeepWhole {}
EOF

cat > "$work/src/ka/FieldOnlyType.java" <<'EOF'
package ka;
public final class FieldOnlyType {}
EOF

cat > "$work/src/ka/FieldHolder.java" <<'EOF'
package ka;
public class FieldHolder {
    @KeepClass
    public static FieldOnlyType onlyRef;
}
EOF

cat > "$work/src/ka/RuntimeOnly.java" <<'EOF'
package ka;
public class RuntimeOnly {
    @KeepRuntime
    public static int ping() { return 42; }
}
EOF

cat > "$work/src/ka/Callbacks.java" <<'EOF'
package ka;
public class Callbacks {
    @KeepClass
    public static int keptStaticField = 321;
    @KeepClass
    public int keptInstField;

    @KeepClass
    public Callbacks(int seed) {
        this.keptInstField = seed;
    }

    @KeepClass
    public int onEvent(int x) {
        return keptInstField + x;
    }

    @KeepClass
    public static int onStatic(int x) {
        return x * 10;
    }

    @KeepRuntime
    public static String rtMethod() {
        return "rt-ok";
    }

    public void unannotatedSibling() {
        keptStaticField = -999;
    }
}
EOF

cat > "$work/src/ka/WholeKept.java" <<'EOF'
package ka;
@KeepWhole
public class WholeKept {
    public WholeKept() {}
    public int helper() { return 99; }
}
EOF

cat > "$work/src/ka/SubCallbacks.java" <<'EOF'
package ka;
public class SubCallbacks extends Callbacks {
    @KeepClass
    public SubCallbacks(int seed) { super(seed); }
    @Override
    public int onEvent(int x) { return keptInstField + x * 2; }
}
EOF

cat > "$work/src/ka/Unrelated.java" <<'EOF'
package ka;
public class Unrelated {
    public static int nope() { return 1; }
}
EOF

cat > "$work/src/ka/RefOnly.java" <<'EOF'
package ka;
public class RefOnly {
    @KeepClass
    public static int hiddenByDefault() { return 55; }
}
EOF

cat > "$work/src/ka/Main.java" <<'EOF'
package ka;
public class Main {
    static native void runCheck(boolean expectKept, Class<?> refOnly);
    public static void main(String[] args) {
        boolean expectKept = args.length > 0 && "kept".equals(args[0]);
        runCheck(expectKept, RefOnly.class);
        System.out.println(expectKept ? "KEEP_ANNO_KEPT_OK" : "KEEP_ANNO_PRUNED_OK");
    }
}
EOF

cat > "$work/src/ka/DexMain.java" <<'EOF'
package ka;
import java.lang.reflect.Method;
public class DexMain {
    public static void main(String[] args) throws Exception {
        boolean expectKept = args.length > 0 && "kept".equals(args[0]);
        String targetName = args[1];
        if (expectKept) {
            Class<?> cb = Class.forName(targetName);
            Method m = cb.getDeclaredMethod("onStatic", int.class);
            Object r = m.invoke(null, 6);
            if (!Integer.valueOf(60).equals(r)) throw new AssertionError("dex onStatic=" + r);
            Method rm = cb.getDeclaredMethod("rtMethod");
            if (!"rt-ok".equals(rm.invoke(null))) throw new AssertionError("dex rtMethod");
            boolean prunedSib = false;
            try {
                Method sib = cb.getDeclaredMethod("unannotatedSibling");
                Object inst = cb.getDeclaredConstructor(int.class).newInstance(3);
                sib.invoke(inst);
            } catch (UnsupportedOperationException e) {
                prunedSib = true;
            }
            if (!prunedSib) throw new AssertionError("dex unannotatedSibling was not shaken");
            System.out.println("DEX_KEEP_ANNO_KEPT_OK");
        } else {
            boolean missing = false;
            try {
                Class.forName(targetName);
            } catch (ClassNotFoundException e) {
                missing = true;
            }
            if (!missing) throw new AssertionError("dex Callbacks should be pruned");
            System.out.println("DEX_KEEP_ANNO_PRUNED_OK");
        }
    }
}
EOF

"${javac_cmd[@]}" -encoding UTF-8 --release 17 -d "$work/cls_lib" \
    "$work/src/ka/KeepClass.java" \
    "$work/src/ka/KeepRuntime.java" \
    "$work/src/ka/KeepWhole.java" \
    "$work/src/ka/FieldOnlyType.java" \
    "$work/src/ka/FieldHolder.java" \
    "$work/src/ka/RuntimeOnly.java" \
    "$work/src/ka/Callbacks.java" \
    "$work/src/ka/SubCallbacks.java" \
    "$work/src/ka/WholeKept.java" \
    "$work/src/ka/Unrelated.java" \
    "$work/src/ka/RefOnly.java"
"${jar_cmd[@]}" cf "$work/libs.jar" -C "$work/cls_lib" .

"${javac_cmd[@]}" -encoding UTF-8 --release 17 -cp "$work/cls_lib" -d "$work/cls_main" "$work/src/ka/Main.java"
"${javac_cmd[@]}" -encoding UTF-8 --release 17 -cp "$work/cls_lib" -d "$work/cls_dex_main" "$work/src/ka/DexMain.java"

cat > "$work/bridge.c" <<'EOF'
#include <jni.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void die(const char* msg) {
    fprintf(stderr, "FAIL bridge: %s\n", msg);
    exit(1);
}

static void expect_exc(JNIEnv* env, const char* cls_name, const char* msg) {
    jthrowable ex = (*env)->ExceptionOccurred(env);
    if (!ex) die(msg);
    (*env)->ExceptionClear(env);
    jclass c = (*env)->FindClass(env, cls_name);
    if (!c || !(*env)->IsInstanceOf(env, ex, c)) die(msg);
}

JNIEXPORT void JNICALL Java_ka_Main_runCheck(JNIEnv* env, jclass self, jboolean expect_kept, jclass ref_only) {
    (void)self;
    jclass unrelated = (*env)->FindClass(env, "ka/Unrelated");
    if (unrelated != NULL) die("Unrelated should always be pruned");
    expect_exc(env, "java/lang/NoClassDefFoundError", "Unrelated NoClassDefFoundError");

    if (!expect_kept) {
        if ((*env)->FindClass(env, "ka/Callbacks") != NULL) die("Callbacks should be pruned");
        expect_exc(env, "java/lang/NoClassDefFoundError", "Callbacks NoClassDefFoundError");
        if ((*env)->FindClass(env, "ka/WholeKept") != NULL) die("WholeKept should be pruned");
        expect_exc(env, "java/lang/NoClassDefFoundError", "WholeKept NoClassDefFoundError");
        if ((*env)->FindClass(env, "ka/RuntimeOnly") != NULL) die("RuntimeOnly should be pruned");
        expect_exc(env, "java/lang/NoClassDefFoundError", "RuntimeOnly NoClassDefFoundError");
        if ((*env)->FindClass(env, "ka/FieldHolder") != NULL) die("FieldHolder should be pruned");
        expect_exc(env, "java/lang/NoClassDefFoundError", "FieldHolder NoClassDefFoundError");
        jmethodID hid = (*env)->GetStaticMethodID(env, ref_only, "hiddenByDefault", "()I");
        if (hid != NULL) {
            (*env)->CallStaticIntMethod(env, ref_only, hid);
            expect_exc(env, "java/lang/AbstractMethodError", "hiddenByDefault should be shaken");
        } else {
            (*env)->ExceptionClear(env);
        }
        return;
    }

    jclass cb_cls = (*env)->FindClass(env, "ka/Callbacks");
    if (!cb_cls) die("Callbacks missing");
    jclass fh_cls = (*env)->FindClass(env, "ka/FieldHolder");
    if (!fh_cls) die("FieldHolder missing");
    if (!(*env)->GetStaticFieldID(env, fh_cls, "onlyRef", "Lka/FieldOnlyType;")) die("FieldHolder.onlyRef");
    if (!(*env)->FindClass(env, "ka/FieldOnlyType")) die("FieldOnlyType missing");
    jclass ro_cls = (*env)->FindClass(env, "ka/RuntimeOnly");
    if (!ro_cls) die("RuntimeOnly missing");
    jmethodID ro_ping = (*env)->GetStaticMethodID(env, ro_cls, "ping", "()I");
    if (!ro_ping || (*env)->CallStaticIntMethod(env, ro_cls, ro_ping) != 42) die("RuntimeOnly.ping");

    jfieldID sf = (*env)->GetStaticFieldID(env, cb_cls, "keptStaticField", "I");
    if (!sf || (*env)->GetStaticIntField(env, cb_cls, sf) != 321) die("keptStaticField");
    jfieldID inf = (*env)->GetFieldID(env, cb_cls, "keptInstField", "I");
    if (!inf) die("keptInstField");

    jmethodID ctor = (*env)->GetMethodID(env, cb_cls, "<init>", "(I)V");
    jmethodID on_ev = (*env)->GetMethodID(env, cb_cls, "onEvent", "(I)I");
    jmethodID on_st = (*env)->GetStaticMethodID(env, cb_cls, "onStatic", "(I)I");
    jmethodID rt_m = (*env)->GetStaticMethodID(env, cb_cls, "rtMethod", "()Ljava/lang/String;");
    if (!ctor || !on_ev || !on_st || !rt_m) die("annotated method IDs missing");

    jobject cb = (*env)->NewObject(env, cb_cls, ctor, 10);
    if (!cb || (*env)->GetIntField(env, cb, inf) != 10) die("ctor / keptInstField");
    if ((*env)->CallIntMethod(env, cb, on_ev, 5) != 15) die("onEvent");
    jclass sub_cls = (*env)->FindClass(env, "ka/SubCallbacks");
    if (!sub_cls) die("SubCallbacks missing");
    jobject sub = (*env)->NewObject(env, sub_cls, (*env)->GetMethodID(env, sub_cls, "<init>", "(I)V"), 10);
    if (!sub || (*env)->CallIntMethod(env, sub, on_ev, 5) != 20) die("SubCallbacks virtual onEvent");
    if ((*env)->CallStaticIntMethod(env, cb_cls, on_st, 7) != 70) die("onStatic");

    jstring rs = (jstring)(*env)->CallStaticObjectMethod(env, cb_cls, rt_m);
    const char* rsu = (*env)->GetStringUTFChars(env, rs, NULL);
    if (!rsu || strcmp(rsu, "rt-ok") != 0) die("rtMethod");
    (*env)->ReleaseStringUTFChars(env, rs, rsu);

    jmethodID sib = (*env)->GetMethodID(env, cb_cls, "unannotatedSibling", "()V");
    if (sib != NULL) {
        (*env)->CallVoidMethod(env, cb, sib);
        expect_exc(env, "java/lang/AbstractMethodError", "unannotatedSibling should be shaken");
    } else {
        (*env)->ExceptionClear(env);
    }

    jclass wk_cls = (*env)->FindClass(env, "ka/WholeKept");
    if (!wk_cls) die("WholeKept missing");
    jobject wk = (*env)->NewObject(env, wk_cls, (*env)->GetMethodID(env, wk_cls, "<init>", "()V"));
    if ((*env)->CallIntMethod(env, wk, (*env)->GetMethodID(env, wk_cls, "helper", "()I")) != 99) {
        die("WholeKept.helper");
    }

    jmethodID hid = (*env)->GetStaticMethodID(env, ref_only, "hiddenByDefault", "()I");
    if (!hid || (*env)->CallStaticIntMethod(env, ref_only, hid) != 55) die("hiddenByDefault");
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionDescribe(env); die("unexpected exc"); }
}
EOF

"$cc" -std=c11 -O2 -Wall -Wextra -Werror -I"$jdk/include" -I"$jdk/include/linux" \
    -c "$work/bridge.c" -o "$work/bridge.o"
"$ar_bin" rcs "$work/libbridge.a" "$work/bridge.o"

# 3. Default --shake-methods across stw & none (all 3 spellings, space & = forms)
for gc in stw none; do
    "$mcj" aot --no-android --shake-methods --gc="$gc" -O1 \
        --keep-annotated ka/KeepClass \
        --keep-annotated=ka.KeepRuntime \
        --keep-annotated=Lka/KeepWhole\; \
        --native-lib "$work/libbridge.a" \
        -cp "$work/libs.jar" --main ka.Main "$work/cls_main" \
        -o "$work/app_kept_${gc}"
    out=$("$work/app_kept_${gc}" kept)
    [[ "$out" == "KEEP_ANNO_KEPT_OK" ]] || { echo "FAIL kept ($gc): $out" >&2; exit 1; }
    if nm "$work/app_kept_${gc}" | grep -q 'unannotatedSibling'; then
        echo "FAIL: unannotatedSibling compiled into app_kept_${gc}" >&2
        exit 1
    fi
    echo "JNI --shake-methods kept ($gc) OK"

    "$mcj" aot --no-android --shake-methods --gc="$gc" -O1 \
        --native-lib "$work/libbridge.a" \
        -cp "$work/libs.jar" --main ka.Main "$work/cls_main" \
        -o "$work/app_pruned_${gc}"
    out=$("$work/app_pruned_${gc}" pruned)
    [[ "$out" == "KEEP_ANNO_PRUNED_OK" ]] || { echo "FAIL pruned ($gc): $out" >&2; exit 1; }
    echo "JNI --shake-methods pruned ($gc) OK"
done

# 4. --no-shake-methods (class-level tree-shaking)
"$mcj" aot --no-android --no-shake-methods --gc=stw -O1 \
    --keep-annotated ka/KeepClass \
    --keep-annotated=Lka/KeepWhole\; \
    -cp "$work/libs.jar" --main ka.DexMain "$work/cls_dex_main" \
    --emit-llvm -o "$work/noshake.ll"
grep -q 'g_ci_ka_sCallbacks' "$work/noshake.ll"
grep -q 'g_ci_ka_sWholeKept' "$work/noshake.ll"
if grep -q 'g_ci_ka_sUnrelated' "$work/noshake.ll"; then
    echo "FAIL: Unrelated kept under --no-shake-methods" >&2
    exit 1
fi
echo "--no-shake-methods OK"

# 5. .dex input (both CLASS- and RUNTIME-retained annotations via mcj dex)
"$mcj" dex "$work/cls_lib" -o "$work/libs.dex"
"$mcj" aot --no-android --shake-methods --gc=stw -O1 \
    --keep-annotated=ka.KeepClass \
    --keep-annotated ka/KeepRuntime \
    -cp "$work/libs.dex" --main ka.DexMain "$work/cls_dex_main" \
    -o "$work/dex_kept"
out=$("$work/dex_kept" kept ka.Callbacks)
[[ "$out" == "DEX_KEEP_ANNO_KEPT_OK" ]] || { echo "FAIL dex kept: $out" >&2; exit 1; }
if nm "$work/dex_kept" | grep -q 'unannotatedSibling'; then
    echo "FAIL: unannotatedSibling compiled into dex_kept" >&2
    exit 1
fi

"$mcj" aot --no-android --shake-methods --gc=stw -O1 \
    -cp "$work/libs.dex" --main ka.DexMain "$work/cls_dex_main" \
    -o "$work/dex_pruned"
out=$("$work/dex_pruned" pruned ka.Callbacks)
[[ "$out" == "DEX_KEEP_ANNO_PRUNED_OK" ]] || { echo "FAIL dex pruned: $out" >&2; exit 1; }
echo ".dex input (kept + pruned) OK"

# 6. Top-level mcj --native forwarding
"$mcj" --no-android --native "$work/top_native" -O0 \
    --keep-annotated=ka.KeepClass \
    --keep-annotated=Lka/KeepRuntime\; \
    -cp "$work/libs.jar" --main ka.DexMain "$work/src/ka/DexMain.java"
out=$("$work/top_native" kept ka.Callbacks)
[[ "$out" == "DEX_KEEP_ANNO_KEPT_OK" ]] || { echo "FAIL top-level --native: $out" >&2; exit 1; }
echo "Top-level mcj --native OK"

echo "KEEP_ANNOTATED_TESTS_PASSED"
