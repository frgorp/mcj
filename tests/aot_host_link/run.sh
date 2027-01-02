#!/usr/bin/env bash
# End-to-end test for --native-lib, --link-arg, --no-main, mcj_host_post_init,
# and --allow-unsupported-define-class across host ELF and Windows x86_64 COFF.
# Overrides: MCJ, MCJ_RUNTIME_DIR, JAVA17_HOME, MCJ_CLANG, MCJ_MINGW_SYSROOT, MCJ_CACHE_DIR.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
export MCJ_RUNTIME_DIR=${MCJ_RUNTIME_DIR:-$root/src/native/runtime}
work=$(mktemp -d "${TMPDIR:-/tmp}/mcj-host-link.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
export MCJ_CACHE_DIR=${MCJ_CACHE_DIR:-$work/cache}

jdk=${JAVA17_HOME:-$HOME/.cache/mulingo-toolchain/jdk-17}
if [[ ! -x $jdk/bin/javac ]]; then
    jdk=${JAVA_HOME:-$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")}
fi
test -x "$jdk/bin/javac" || { echo "javac not found" >&2; exit 1; }

cc=${MCJ_CLANG:-}
if [[ -z $cc ]]; then
    for cand in /usr/lib/llvm-*/bin/clang; do
        [[ -x $cand ]] && cc=$cand
    done
fi
[[ -z $cc ]] && cc=$(command -v clang || command -v cc)
ar_bin=$(dirname "$cc")/llvm-ar
[[ -x $ar_bin ]] || ar_bin=$(command -v llvm-ar || command -v ar)
objdump_bin=$(dirname "$cc")/llvm-objdump
[[ -x $objdump_bin ]] || objdump_bin=$(command -v llvm-objdump || command -v objdump)

# 1. CLI validation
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
check_rc2 "$mcj" aot --native-lib
check_rc2 "$mcj" aot --native-lib=
check_rc2 "$mcj" aot --link-arg
check_rc2 "$mcj" aot --link-arg=
check_rc2 "$mcj" --native-lib
check_rc2 "$mcj" --link-arg=
"$mcj" --help | grep -q -- '--native-lib'
"$mcj" --help | grep -q -- '--link-arg'
"$mcj" --help | grep -q -- '--no-main'
"$mcj" --help | grep -q -- '--allow-unsupported-define-class'
echo "CLI flag checks OK"

# 2. Compile Java fixtures into separate directories (--shared keeps all input classes)
mkdir -p "$work/cls_host" "$work/cls_def"
"$jdk/bin/javac" -encoding UTF-8 --release 17 -d "$work/cls_host" "$here/HostLinkTest.java"
"$jdk/bin/javac" -encoding UTF-8 --release 17 -d "$work/cls_def" "$here/DefineClassTest.java"

# Missing --native-lib must fail cleanly
set +e
out=$("$mcj" aot --native-lib "$work/does_not_exist.a" "$work/cls_host" --main hostlink.HostLinkTest -o "$work/nope" 2>&1)
rc=$?
set -e
test "$rc" -ne 0
echo "$out" | grep -q -- '--native-lib not found'

# 3. Write portable C host stubs
cat > "$work/extra.c" <<'EOF'
int extra_mul_impl(int a, int b) {
    return a * b;
}
EOF

cat > "$work/jni.c" <<'EOF'
extern int extra_mul_impl(int a, int b);
extern int g_post_init_argc;
int internal_non_jni_helper(void) {
    return 7;
}
int JNI_OnLoad(void* vm, void* reserved) {
    (void)vm;
    (void)reserved;
    return 0x00010006;
}
int Java_hostlink_HostLinkTest_add(void* env, void* cls, int a, int b) {
    (void)env;
    (void)cls;
    return a + b;
}
#ifdef _WIN32
__declspec(dllexport)
#endif
int Java_hostlink_HostLinkTest_extraMul(void* env, void* cls, int a, int b) {
    (void)env;
    (void)cls;
    return extra_mul_impl(a, b);
}
int Java_hostlink_HostLinkTest_postInitArgc(void* env, void* cls) {
    (void)env;
    (void)cls;
    return g_post_init_argc;
}
EOF

cat > "$work/state_default.c" <<'EOF'
int g_post_init_argc = -1;
EOF

cat > "$work/host_hook.c" <<'EOF'
#include <stdio.h>
int g_post_init_argc = -1;
void mcj_host_post_init(int argc, char** argv) {
    g_post_init_argc = argc;
    printf("POST_INIT argc=%d arg1=%s\n", argc, (argc > 1 && argv && argv[1]) ? argv[1] : "<none>");
    fflush(stdout);
}
EOF

cat > "$work/host_main.c" <<'EOF'
#include <stdio.h>
extern int mcj_aot_main(int argc, char** argv);
int main(int argc, char** argv) {
    printf("HOST_MAIN_ENTER argc=%d\n", argc);
    fflush(stdout);
    int rc = mcj_aot_main(argc, argv);
    printf("HOST_MAIN_EXIT rc=%d\n", rc);
    return rc;
}
EOF

# 4. Build host static archives, object files, and shared library
"$cc" -O2 -c "$work/extra.c" -o "$work/extra.o"
"$ar_bin" rcs "$work/libextra.a" "$work/extra.o"
"$cc" -O2 -c "$work/jni.c" -o "$work/jni.o"
"$ar_bin" rcs "$work/libjni.a" "$work/jni.o"
"$cc" -O2 -c "$work/state_default.c" -o "$work/state_default.o"
"$ar_bin" rcs "$work/libstate_default.a" "$work/state_default.o"
"$cc" -O2 -c "$work/host_hook.c" -o "$work/host_hook.o"
"$ar_bin" rcs "$work/libhost_hook.a" "$work/host_hook.o"
"$cc" -O2 -c "$work/host_main.c" -o "$work/host_main.o"
"$cc" -O2 -fPIC -shared "$work/jni.c" "$work/extra.c" "$work/state_default.c" -o "$work/libjni_shared.so"

# 5. IR shape checks for --shared vs --no-main
"$mcj" aot --shared --emit-llvm "$work/cls_host" --main hostlink.HostLinkTest -o "$work/shared.ll"
grep -q 'i32 @mcj_aot_main()' "$work/shared.ll"
grep -q 'define weak dso_local void @mcj_host_post_init(i32 %argc, ptr %argv)' "$work/shared.ll"
"$mcj" aot --no-main --emit-llvm "$work/cls_host" --main hostlink.HostLinkTest -o "$work/nomain.ll"
grep -q 'i32 @mcj_aot_main(i32 %argc, ptr %argv)' "$work/nomain.ll"
! grep -q 'define .*@main(' "$work/nomain.ll"
"$mcj" aot --shared --no-main --emit-llvm "$work/cls_host" --main hostlink.HostLinkTest -o "$work/shared_nomain.ll"
grep -q 'i32 @mcj_aot_main(i32 %argc, ptr %argv)' "$work/shared_nomain.ll"
echo "Entrypoint IR shape checks OK"

# 6. Host link & run matrix (stw, none)
for gc in stw none; do
    # 6a. Default weak mcj_host_post_init (no override) + --native-lib .a + --link-arg
    "$mcj" aot --gc="$gc" -j4 \
        --native-lib "$work/libjni.a" \
        --native-lib="$work/libstate_default.a" \
        --link-arg "-L$work" --link-arg=-lextra \
        "$work/cls_host" --main hostlink.HostLinkTest -o "$work/hl_def_$gc"
    out=$("$work/hl_def_$gc" one two)
    printf '%s\n' "$out" | diff -u - <(printf 'CLINIT\nMAIN sum=42 mul=42 post=-1 args=[one,two]\n')

    # 6b. Strong mcj_host_post_init override via --native-lib .a (must run before CLINIT and MAIN)
    "$mcj" aot --gc="$gc" -j4 \
        --native-lib "$work/libjni.a" \
        --native-lib "$work/libhost_hook.a" \
        --link-arg="-L$work" --link-arg -lextra \
        "$work/cls_host" --main hostlink.HostLinkTest -o "$work/hl_ovr_$gc"
    out=$("$work/hl_ovr_$gc" hello)
    printf '%s\n' "$out" | diff -u - <(printf 'POST_INIT argc=2 arg1=hello\nCLINIT\nMAIN sum=42 mul=42 post=2 args=[hello]\n')

    # 6c. --no-main with C host owning main() in .o
    "$mcj" aot --gc="$gc" -j4 --no-main \
        --native-lib "$work/libjni.a" \
        --native-lib "$work/libhost_hook.a" \
        --native-lib "$work/host_main.o" \
        --link-arg="-L$work" --link-arg=-lextra \
        "$work/cls_host" --main hostlink.HostLinkTest -o "$work/hl_nm_$gc"
    out=$("$work/hl_nm_$gc" alpha beta)
    printf '%s\n' "$out" | diff -u - <(printf 'HOST_MAIN_ENTER argc=3\nPOST_INIT argc=3 arg1=alpha\nCLINIT\nMAIN sum=42 mul=42 post=3 args=[alpha,beta]\nHOST_MAIN_EXIT rc=0\n')
    echo "Host link matrix (--gc=$gc) OK"
done

# 6d. Top-level `mcj --native` path + shared .so via --native-lib
"$mcj" --no-android --native "$work/hl_so" --gc=none -j4 \
    --native-lib="$work/libjni_shared.so" \
    --link-arg="-Wl,-rpath,$work" \
    "$here/HostLinkTest.java"
out=$("$work/hl_so" soarg)
printf '%s\n' "$out" | diff -u - <(printf 'CLINIT\nMAIN sum=42 mul=42 post=-1 args=[soarg]\n')
echo "Host top-level --native + .so --native-lib OK"

# 6e. Host --native-lib calling mcjc_jni_env() + RegisterNatives inside mcj_host_post_init
if [[ -f $jdk/include/jni.h ]]; then
    cat > "$work/RegTest.java" <<'EOF'
package hostlink;
public class RegTest {
    public static native int sub(int a, int b);
    public static void main(String[] args) {
        System.out.println("REG_SUB=" + sub(50, 8));
    }
}
EOF
    cat > "$work/reg_host.c" <<'EOF'
#include <jni.h>
#include <stdio.h>
#include <stdlib.h>
extern void* mcjc_jni_env(void);
static jint my_sub(JNIEnv* env, jclass cls, jint a, jint b) {
    (void)env;
    (void)cls;
    return a - b;
}
void mcj_host_post_init(int argc, char** argv) {
    (void)argc;
    (void)argv;
    JNIEnv* env = (JNIEnv*)mcjc_jni_env();
    jclass cls = (*env)->FindClass(env, "hostlink/RegTest");
    JNINativeMethod m = { "sub", "(II)I", (void*)&my_sub };
    if (!cls || (*env)->RegisterNatives(env, cls, &m, 1) != 0) {
        fprintf(stderr, "RegisterNatives failed\n");
        abort();
    }
}
EOF
    "$cc" -O2 -I"$jdk/include" -I"$jdk/include/linux" -c "$work/reg_host.c" -o "$work/reg_host.o"
    "$ar_bin" rcs "$work/libreg_host.a" "$work/reg_host.o"
    "$mcj" aot --gc=stw -j4 --native-lib "$work/libreg_host.a" "$work/RegTest.java" -o "$work/reg_test"
    test "$("$work/reg_test")" = "REG_SUB=42"
    echo "Host RegisterNatives from mcj_host_post_init OK"
fi

# 7. --allow-unsupported-define-class
set +e
def_err=$("$mcj" aot "$work/cls_def" --main hostlink.DefineClassTest -o "$work/def_fail" 2>&1)
def_rc=$?
set -e
test "$def_rc" -ne 0
echo "$def_err" | grep -q 'closed-world AOT compilation refused'
echo "$def_err" | grep -q 'defineClass'

for gc in stw none; do
    warn=$("$mcj" aot --gc="$gc" -j4 --allow-unsupported-define-class \
        "$work/cls_def" --main hostlink.DefineClassTest -o "$work/def_ok_$gc" 2>&1)
    echo "$warn" | grep -q 'warning: allowing'
    echo "$warn" | grep -q 'defineClass'
    test "$("$work/def_ok_$gc" skip)" = "DEFINE_SKIP_OK"
    test "$("$work/def_ok_$gc" catch-cl)" = "DEFINE_CL_CAUGHT_OK"
    test "$("$work/def_ok_$gc" catch-mh)" = "DEFINE_MH_CAUGHT_OK"
    test "$("$work/def_ok_$gc" catch-hidden)" = "DEFINE_HIDDEN_CAUGHT_OK"
    test "$("$work/def_ok_$gc" catch-mr)" = "DEFINE_MR_CAUGHT_OK"
    set +e
    unc_out=$("$work/def_ok_$gc" uncaught 2>&1)
    unc_rc=$?
    set -e
    test "$unc_rc" -eq 1
    echo "$unc_out" | grep -q 'UnsupportedOperationException'
    echo "DefineClass soft fallback (--gc=$gc) OK"
done

# 8. Windows x86_64 cross-compile checks (optional if no MinGW-w64 sysroot)
mingw_sys=""
for cand in "${MCJ_MINGW_SYSROOT:-}" "$HOME/.local/cross/usr" "/usr/x86_64-w64-mingw32"; do
    [[ -z $cand ]] && continue
    if [[ -f $cand/x86_64-w64-mingw32/include/windows.h ]]; then
        mingw_sys="$cand"
        break
    elif [[ -f $cand/include/windows.h ]]; then
        mingw_sys="$cand"
        break
    fi
done
if [[ -z $mingw_sys ]]; then
    echo "SKIP Windows x86_64 cross-compile (no MinGW-w64 sysroot found)"
    exit 0
fi

win_sysroot="$mingw_sys"
if [[ $(basename "$mingw_sys") == "x86_64-w64-mingw32" && -f $mingw_sys/include/windows.h ]]; then
    win_sysroot=$(dirname "$mingw_sys")
fi
win_cc_flags=(--target=x86_64-w64-windows-gnu --sysroot="$win_sysroot" -O2)

"$cc" "${win_cc_flags[@]}" -c "$work/extra.c" -o "$work/extra_w.o"
"$ar_bin" rcs "$work/libextra_w.a" "$work/extra_w.o"
"$cc" "${win_cc_flags[@]}" -c "$work/jni.c" -o "$work/jni_w.o"
"$ar_bin" rcs "$work/libjni_w.a" "$work/jni_w.o"
"$cc" "${win_cc_flags[@]}" -c "$work/state_default.c" -o "$work/state_default_w.o"
"$ar_bin" rcs "$work/libstate_default_w.a" "$work/state_default_w.o"
"$cc" "${win_cc_flags[@]}" -c "$work/host_hook.c" -o "$work/host_hook_w.o"
"$ar_bin" rcs "$work/libhost_hook_w.a" "$work/host_hook_w.o"
"$cc" "${win_cc_flags[@]}" -c "$work/host_main.c" -o "$work/host_main_w.o"

# Windows IR checks
"$mcj" aot --target windows-x86_64 --no-main --emit-llvm "$work/cls_host" \
    --main hostlink.HostLinkTest -o "$work/win_nomain.ll"
grep -q 'define dso_local dllexport i32 @mcj_aot_main(i32 %argc, ptr %argv)' "$work/win_nomain.ll"
grep -q 'define weak dso_local void @mcj_host_post_init(i32 %argc, ptr %argv)' "$work/win_nomain.ll"
! grep -q 'define .*@main(' "$work/win_nomain.ll"

check_win_pe() {
    local exe=$1
    local expect_export=$2
    local max_exports=${3:-31}
    file -b "$exe" | grep -q 'PE32+ executable.*x86-64'
    "$objdump_bin" -p "$exe" > "$work/pe_headers.txt"
    local dlls
    dlls=$(awk '/DLL Name:/{print tolower($3)}' "$work/pe_headers.txt")
    while IFS= read -r d; do
        [[ -z $d ]] && continue
        case "$d" in
            kernel32.dll|msvcrt.dll|psapi.dll|advapi32.dll|user32.dll|ws2_32.dll|crypt32.dll|bcrypt.dll|api-ms-win-*) ;;
            *) echo "FAIL: unexpected DLL dependency $d in $exe" >&2; exit 1 ;;
        esac
    done <<< "$dlls"
    awk '/Export Table:/{flag=1; next} flag && /^$/{flag=0} flag && /^[[:space:]]*[0-9]+[[:space:]]+0x/{print $3}' \
        "$work/pe_headers.txt" > "$work/pe_exports.txt"
    local exp_cnt
    exp_cnt=$(wc -l < "$work/pe_exports.txt")
    echo "  $(basename "$exe"): exports=$exp_cnt"
    if [[ $exp_cnt -gt $max_exports ]]; then
        echo "FAIL: $exe exported $exp_cnt symbols (max $max_exports)" >&2
        exit 1
    fi
    if grep -qE '^(_ZN|rt_|internal_non_jni_helper)' "$work/pe_exports.txt"; then
        echo "FAIL: $exe leaked non-JNI/runtime export:" >&2
        grep -E '^(_ZN|rt_|internal_non_jni_helper)' "$work/pe_exports.txt" | head -n 5 >&2
        exit 1
    fi
    if [[ -n $expect_export ]]; then
        local sym
        for sym in $expect_export; do
            if ! grep -qx "$sym" "$work/pe_exports.txt"; then
                echo "FAIL: $exe missing expected export $sym" >&2
                cat "$work/pe_exports.txt" >&2
                exit 1
            fi
        done
    fi
}

# Windows default (no override) + selective JNI exports (including dllexport + JNI_OnLoad)
"$mcj" aot --target windows-x86_64 --gc=none -j4 \
    --native-lib "$work/libjni_w.a" \
    --native-lib "$work/libstate_default_w.a" \
    --link-arg="-L$work" --link-arg=-lextra_w \
    "$work/cls_host" --main hostlink.HostLinkTest -o "$work/win_def.exe"
check_win_pe "$work/win_def.exe" "Java_hostlink_HostLinkTest_add Java_hostlink_HostLinkTest_extraMul JNI_OnLoad mcj_jni_set_library_hooks" 31
"$objdump_bin" -d --disassemble-symbols=main "$work/win_def.exe" > "$work/win_def_main.asm"
grep -q 'weak\.mcj_host_post_init\.default' "$work/win_def_main.asm"

# Second cached link (100% .o cache hits, no work_dir) must still emit .def and clean it up
"$mcj" aot --target windows-x86_64 --gc=none -j4 \
    --native-lib "$work/libjni_w.a" \
    --native-lib "$work/libstate_default_w.a" \
    --link-arg="-L$work" --link-arg=-lextra_w \
    "$work/cls_host" --main hostlink.HostLinkTest -o "$work/win_def_cached.exe"
check_win_pe "$work/win_def_cached.exe" "Java_hostlink_HostLinkTest_add JNI_OnLoad" 31
test -z "$(find "$MCJ_CACHE_DIR" -maxdepth 1 -name 'aot-exports-*.def')"

# Windows override + --gc=stw
"$mcj" aot --target windows-x86_64 --gc=stw -j4 \
    --native-lib "$work/libjni_w.a" \
    --native-lib "$work/libhost_hook_w.a" \
    --link-arg="-L$work" --link-arg=-lextra_w \
    "$work/cls_host" --main hostlink.HostLinkTest -o "$work/win_ovr.exe"
check_win_pe "$work/win_ovr.exe" "Java_hostlink_HostLinkTest_add JNI_OnLoad" 31
"$objdump_bin" -d --disassemble-symbols=main "$work/win_ovr.exe" > "$work/win_ovr_main.asm"
grep -q '<mcj_host_post_init>' "$work/win_ovr_main.asm"

# Windows --no-main with C host main()
"$mcj" aot --target windows-x86_64 --gc=none --no-main -j4 \
    --native-lib "$work/libjni_w.a" \
    --native-lib "$work/libhost_hook_w.a" \
    --native-lib "$work/host_main_w.o" \
    --link-arg="-L$work" --link-arg=-lextra_w \
    "$work/cls_host" --main hostlink.HostLinkTest -o "$work/win_nm.exe"
check_win_pe "$work/win_nm.exe" "mcj_aot_main Java_hostlink_HostLinkTest_add JNI_OnLoad" 31
"$objdump_bin" -d --disassemble-symbols=main "$work/win_nm.exe" > "$work/win_nm_main.asm"
grep -q '<mcj_aot_main>' "$work/win_nm_main.asm"

# Windows --shared .dll with JNI + --native-lib
"$mcj" aot --target windows-x86_64 --gc=none --shared -j4 \
    --native-lib "$work/libjni_w.a" \
    --native-lib "$work/libstate_default_w.a" \
    --link-arg="-L$work" --link-arg=-lextra_w \
    "$work/cls_host" --main hostlink.HostLinkTest -o "$work/win_host.dll"
check_win_pe "$work/win_host.dll" "mcj_aot_main mcj_jni_set_library_hooks Java_hostlink_HostLinkTest_add JNI_OnLoad" 31

# Windows pure .exe (0 exports) and pure --shared .dll (1 export: mcj_aot_main)
"$mcj" aot --target windows-x86_64 --gc=none -j4 "$root/tests/fixtures/CoreTest.java" -o "$work/win_core.exe"
check_win_pe "$work/win_core.exe" "" 0
"$mcj" aot --target windows-x86_64 --gc=stw --shared -j4 "$root/tests/fixtures/CoreTest.java" -o "$work/win_core.dll"
check_win_pe "$work/win_core.dll" "mcj_aot_main" 1

# Windows --allow-unsupported-define-class (pure .exe -> 0 exports)
set +e
"$mcj" aot --target windows-x86_64 "$work/cls_def" --main hostlink.DefineClassTest -o "$work/win_def_fail.exe" >/dev/null 2>&1
wrc=$?
set -e
test "$wrc" -ne 0
"$mcj" aot --target windows-x86_64 --gc=none -j4 --allow-unsupported-define-class \
    "$work/cls_def" --main hostlink.DefineClassTest -o "$work/win_def_ok.exe" 2>&1 | grep -q 'warning: allowing'
check_win_pe "$work/win_def_ok.exe" "" 0

echo "Windows x86_64 cross-compile checks OK"
echo "ALL_HOST_LINK_TESTS_PASSED"
