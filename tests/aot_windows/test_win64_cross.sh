#!/usr/bin/env bash
# End-to-end verification of `mcj aot --target windows-x86_64` cross-compilation.
# Exits 0 with a SKIP message if no MinGW-w64 sysroot is found.
# Overrides: MCJ, MCJ_RUNTIME_DIR, MCJ_CLANG, MCJ_MINGW_SYSROOT, MCJ_JOBS.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
export MCJ_RUNTIME_DIR=${MCJ_RUNTIME_DIR:-$root/src/native/runtime}
jobs=${MCJ_JOBS:-4}

if [[ ! -x $mcj ]]; then
    echo "FAIL: mcj binary not found or not executable: $mcj" >&2
    exit 1
fi

probe_mingw_sysroot() {
    local cand=$1
    [[ -n $cand ]] || return 1
    [[ -f $cand/x86_64-w64-mingw32/include/windows.h || -f $cand/include/windows.h ]]
}

mingw_found=0
if [[ -n ${MCJ_MINGW_SYSROOT:-} ]]; then
    if probe_mingw_sysroot "$MCJ_MINGW_SYSROOT"; then
        mingw_found=1
    fi
else
    for cand in "$HOME/.local/cross/usr" "/usr/x86_64-w64-mingw32"; do
        if probe_mingw_sysroot "$cand"; then
            mingw_found=1
            break
        fi
    done
fi
if [[ $mingw_found -eq 0 ]]; then
    echo "SKIP: Windows x86_64 cross-compile test (no MinGW-w64 sysroot found)"
    exit 0
fi

find_llvm_tool() {
    local name=$1
    local cc=${MCJ_CLANG:-}
    if [[ -z $cc ]]; then
        local c
        for c in /usr/lib/llvm-*/bin/clang; do
            [[ -x $c ]] && cc=$c
        done
    fi
    if [[ -n $cc ]]; then
        local dir real_dir
        dir=$(dirname "$cc")
        [[ -x $dir/$name ]] && { echo "$dir/$name"; return 0; }
        real_dir=$(dirname "$(readlink -f "$cc" 2>/dev/null || echo "$cc")")
        [[ -x $real_dir/$name ]] && { echo "$real_dir/$name"; return 0; }
    fi
    local found
    found=$(command -v "$name" 2>/dev/null || true)
    if [[ -n $found ]]; then
        echo "$found"
        return 0
    fi
    local t=""
    for c in /usr/lib/llvm-*/bin/"$name"; do
        [[ -x $c ]] && t=$c
    done
    if [[ -n $t ]]; then
        echo "$t"
        return 0
    fi
    return 1
}

objdump_bin=$(find_llvm_tool llvm-objdump) || { echo "FAIL: llvm-objdump not found" >&2; exit 1; }
readobj_bin=$(find_llvm_tool llvm-readobj) || { echo "FAIL: llvm-readobj not found" >&2; exit 1; }
nm_bin=$(find_llvm_tool llvm-nm) || { echo "FAIL: llvm-nm not found" >&2; exit 1; }
command -v file >/dev/null 2>&1 || { echo "FAIL: file command not found" >&2; exit 1; }
command -v unzip >/dev/null 2>&1 || { echo "FAIL: unzip command not found" >&2; exit 1; }
command -v zip >/dev/null 2>&1 || { echo "FAIL: zip command not found" >&2; exit 1; }

work=$(mktemp -d "${TMPDIR:-/tmp}/win64-cross.XXXXXXXX")
trap 'rm -rf "$work"' EXIT

orig_cache=${MCJ_CACHE_DIR:-$HOME/.cache/mcj}
export MCJ_CACHE_DIR="$work/cache"
mkdir -p "$MCJ_CACHE_DIR" "$work/out" "$work/def"

# Reuse an already-downloaded zlib source tarball read-only when present so
# offline runs succeed while still exercising on-demand SHA-256 verification
# and static libz.a cross-compilation inside the isolated cache.
if [[ -f $orig_cache/third_party/src/zlib-1.3.1.tar.gz ]]; then
    mkdir -p "$MCJ_CACHE_DIR/third_party/src"
    cp "$orig_cache/third_party/src/zlib-1.3.1.tar.gz" \
        "$MCJ_CACHE_DIR/third_party/src/zlib-1.3.1.tar.gz"
fi

run_aot() {
    local label=$1
    shift
    local log="$work/build.log"
    if ! "$mcj" aot -j"$jobs" --target windows-x86_64 "$@" >"$log" 2>&1; then
        echo "FAIL: $label" >&2
        cat "$log" >&2
        exit 1
    fi
}

check_rc2() {
    local label=$1
    shift
    local out=""
    local rc=0
    set +e
    out=$("$mcj" aot "$@" 2>&1)
    rc=$?
    set -e
    if [[ $rc -ne 2 ]]; then
        echo "FAIL: $label expected exit 2, got $rc: $out" >&2
        exit 1
    fi
}

check_pe() {
    local bin=$1
    local kind=$2       # console | windows | dll
    local expect_jni=$3 # 0 | 1
    local base
    base=$(basename "$bin")

    [[ -f $bin ]] || { echo "FAIL: missing output $bin" >&2; exit 1; }

    local finfo
    finfo=$(file -b "$bin")
    echo "$finfo" | grep -q 'PE32+ executable.*x86-64' || {
        echo "FAIL: $base is not PE32+ x86-64: $finfo" >&2
        exit 1
    }

    local pe_hdr="$work/pe_hdr.txt"
    local pe_sec="$work/pe_sec.txt"
    local pe_sym="$work/pe_sym.txt"
    "$objdump_bin" -p "$bin" >"$pe_hdr"
    "$objdump_bin" -h "$bin" >"$pe_sec"
    "$nm_bin" "$bin" >"$pe_sym" 2>/dev/null || true

    case "$kind" in
        console)
            echo "$finfo" | grep -q '(console)' || {
                echo "FAIL: $base expected console in file output: $finfo" >&2
                exit 1
            }
            grep -qE '^Subsystem[[:space:]]+00000003' "$pe_hdr" || {
                echo "FAIL: $base expected Windows CUI subsystem (00000003)" >&2
                exit 1
            }
            ;;
        windows)
            echo "$finfo" | grep -q '(GUI)' || {
                echo "FAIL: $base expected GUI in file output: $finfo" >&2
                exit 1
            }
            grep -qE '^Subsystem[[:space:]]+00000002' "$pe_hdr" || {
                echo "FAIL: $base expected Windows GUI subsystem (00000002)" >&2
                exit 1
            }
            ;;
        dll)
            echo "$finfo" | grep -q '(DLL)' || {
                echo "FAIL: $base expected DLL in file output: $finfo" >&2
                exit 1
            }
            grep -qE '[[:space:]]mcj_aot_main$' "$pe_hdr" || {
                echo "FAIL: $base missing exported symbol mcj_aot_main" >&2
                exit 1
            }
            ;;
        *)
            echo "FAIL: unknown PE kind $kind" >&2
            exit 1
            ;;
    esac

    local dlls
    dlls=$(awk '/DLL Name:/{print tolower($3)}' "$pe_hdr" | sort -u)
    [[ -n $dlls ]] || { echo "FAIL: $base has no recorded DLL imports" >&2; exit 1; }
    local d
    while IFS= read -r d; do
        [[ -n $d ]] || continue
        case "$d" in
            kernel32.dll|msvcrt.dll|ucrtbase.dll|psapi.dll|advapi32.dll|user32.dll|ws2_32.dll|crypt32.dll|bcrypt.dll|ntdll.dll|shell32.dll|ole32.dll|api-ms-win-*|ext-ms-win-*)
                ;;
            *)
                echo "FAIL: $base imports non-OS DLL: $d" >&2
                exit 1
                ;;
        esac
    done <<< "$dlls"

    local sec size_hex
    for sec in .pdata .xdata; do
        size_hex=$(awk -v s="$sec" '$2 == s {print $3; exit}' "$pe_sec")
        if [[ -z $size_hex || $((16#$size_hex)) -eq 0 ]]; then
            echo "FAIL: $base missing or empty SEH section $sec" >&2
            exit 1
        fi
    done

    grep -q '__gxx_personality_seh0' "$pe_sym" || {
        echo "FAIL: $base missing __gxx_personality_seh0" >&2
        exit 1
    }
    if grep -q '__gxx_personality_v0' "$pe_sym"; then
        echo "FAIL: $base unexpectedly references __gxx_personality_v0" >&2
        exit 1
    fi

    local jni_cnt
    jni_cnt=$(grep -c 'mcjc_jni_' "$pe_sym" || true)
    if [[ $expect_jni -eq 0 && $jni_cnt -ne 0 ]]; then
        echo "FAIL: $base unexpectedly links mcjc_jni_* ($jni_cnt)" >&2
        exit 1
    fi
    if [[ $expect_jni -eq 1 && $jni_cnt -eq 0 ]]; then
        echo "FAIL: $base missing mcjc_jni_* symbols" >&2
        exit 1
    fi
}

echo "[1/6] CLI validation"
check_rc2 "invalid --target" --target bogus "$root/tests/fixtures/CoreTest.java" -o "$work/x.exe"
check_rc2 "invalid --target=" --target=bogus "$root/tests/fixtures/CoreTest.java" -o "$work/x.exe"
check_rc2 "invalid --subsystem" --target windows-x86_64 --subsystem bogus "$root/tests/fixtures/CoreTest.java" -o "$work/x.exe"
check_rc2 "invalid --subsystem=" --target windows-x86_64 --subsystem=bogus "$root/tests/fixtures/CoreTest.java" -o "$work/x.exe"

echo "[2/6] CoreTest (gc x subsystem + default outputs)"
for gc in none stw; do
    for sub in console windows; do
        out="$work/out/core-$gc-$sub.exe"
        run_aot "CoreTest $gc $sub" --gc="$gc" --subsystem "$sub" \
            "$root/tests/fixtures/CoreTest.java" -o "$out"
        check_pe "$out" "$sub" 0
    done
done
(cd "$work/def" && run_aot "default exe" --gc=none "$root/tests/fixtures/CoreTest.java")
check_pe "$work/def/a.exe" console 0
(cd "$work/def" && run_aot "default dll" --gc=none --shared "$root/tests/fixtures/CoreTest.java")
check_pe "$work/def/mcj_app.dll" dll 0

echo "[3/6] OopAndLambdaTest (gc=none, stw)"
for gc in none stw; do
    out="$work/out/oop-$gc.exe"
    run_aot "OopAndLambdaTest $gc" --gc="$gc" \
        "$root/tests/fixtures/OopAndLambdaTest.java" -o "$out"
    check_pe "$out" console 0
done

echo "[4/6] LLVM IR checks (SEH, datalayout, Win64 JNI narrow ABI, dllexport)"
run_aot "Win64SmokeTest emit-llvm exe" --gc=stw --emit-llvm \
    "$here/Win64SmokeTest.java" -o "$work/out/smoke-stw.ll"
run_aot "Win64SmokeTest emit-llvm dll" --gc=stw --shared --emit-llvm \
    "$here/Win64SmokeTest.java" -o "$work/out/smoke-stw-dll.ll"

for ll in "$work/out/smoke-stw.ll" "$work/out/smoke-stw-dll.ll"; do
    grep -q '^target datalayout = ".*m:w' "$ll" || { echo "FAIL: missing Win64 datalayout in $ll" >&2; exit 1; }
    grep -q '^target triple = "x86_64-w64-windows-gnu"$' "$ll" || { echo "FAIL: missing triple in $ll" >&2; exit 1; }
    grep -q 'personality ptr @__gxx_personality_seh0' "$ll" || { echo "FAIL: missing seh0 personality in $ll" >&2; exit 1; }
    if grep -q '__gxx_personality_v0' "$ll"; then
        echo "FAIL: unexpected __gxx_personality_v0 in $ll" >&2
        exit 1
    fi
    if grep -qE '^(define|@[^ ]+ =)[^"]* hidden ' "$ll"; then
        echo "FAIL: unexpected ELF hidden visibility in $ll" >&2
        exit 1
    fi
    grep 'call .* %native(' "$ll" >"$work/jni_calls.txt"
    jni_calls=$(wc -l <"$work/jni_calls.txt")
    [[ $jni_calls -eq 5 ]] || { echo "FAIL: expected 5 JNI indirect calls in $ll, got $jni_calls" >&2; exit 1; }
    if grep -qE '(^|[^[:alnum:]_])(signext|zeroext)([^[:alnum:]_]|$)' "$work/jni_calls.txt"; then
        echo "FAIL: unexpected signext/zeroext on Win64 JNI call in $ll" >&2
        exit 1
    fi
done
grep -q '^define dso_local dllexport i32 @mcj_aot_main() uwtable personality ptr @__gxx_personality_seh0' \
    "$work/out/smoke-stw-dll.ll" || { echo "FAIL: missing dllexport mcj_aot_main in DLL IR" >&2; exit 1; }

echo "[5/6] Win64SmokeTest (JNI + zlib + File I/O + threads + SEH; exe & dll)"
for gc in none stw; do
    exe="$work/out/smoke-$gc.exe"
    dll="$work/out/smoke-$gc.dll"
    run_aot "Win64SmokeTest exe $gc" --gc="$gc" "$here/Win64SmokeTest.java" -o "$exe"
    check_pe "$exe" console 1
    grep -q 'deflateInit2_' "$work/pe_sym.txt" || { echo "FAIL: $exe missing static zlib deflateInit2_" >&2; exit 1; }
    grep -q 'mcj_file_separator' "$work/pe_sym.txt" || { echo "FAIL: $exe missing mcj_file_separator" >&2; exit 1; }

    run_aot "Win64SmokeTest dll $gc" --gc="$gc" --shared "$here/Win64SmokeTest.java" -o "$dll"
    check_pe "$dll" dll 1
done

"$readobj_bin" --unwind "$work/out/smoke-stw.exe" >"$work/unwind.txt"
grep -q 'RuntimeFunction {' "$work/unwind.txt" || {
    echo "FAIL: smoke-stw.exe has no SEH RuntimeFunction unwind entries" >&2
    exit 1
}

echo "[6/6] Trailing ZIP overlay check"
echo "overlay-payload" >"$work/payload.txt"
(cd "$work" && zip -q overlay.zip payload.txt)
cat "$work/out/smoke-stw.exe" "$work/overlay.zip" >"$work/out/smoke-overlay.exe"
file -k -b "$work/out/smoke-overlay.exe" | grep -q 'PE32+ executable.*x86-64' || {
    echo "FAIL: overlay executable lost PE32+ identification" >&2
    exit 1
}
"$objdump_bin" -f "$work/out/smoke-overlay.exe" | grep -q 'file format coff-x86-64' || {
    echo "FAIL: llvm-objdump rejected overlay executable" >&2
    exit 1
}
set +e
unzip_out=$(unzip -t "$work/out/smoke-overlay.exe" 2>&1)
unzip_rc=$?
set -e
if [[ $unzip_rc -gt 1 ]] || ! echo "$unzip_out" | grep -q 'No errors detected'; then
    echo "FAIL: raw ZIP overlay failed unzip -t (rc=$unzip_rc): $unzip_out" >&2
    exit 1
fi
cp "$work/out/smoke-overlay.exe" "$work/out/smoke-overlay-adj.exe"
zip -q -A "$work/out/smoke-overlay-adj.exe"
unzip -t "$work/out/smoke-overlay-adj.exe" >"$work/unzip_adj.txt" 2>&1
grep -q 'No errors detected' "$work/unzip_adj.txt" || {
    echo "FAIL: adjusted ZIP overlay failed unzip -t" >&2
    exit 1
}
"$objdump_bin" -f "$work/out/smoke-overlay-adj.exe" | grep -q 'file format coff-x86-64' || {
    echo "FAIL: llvm-objdump rejected zip -A overlay executable" >&2
    exit 1
}

echo "WIN64_CROSS_TEST_PASS (12 PE32+ binaries, SEH/IR/JNI/zlib/overlay OK)"
