#!/usr/bin/env bash
# End-to-end test for RTA invokespecial super.foo() resolution under --shake-methods.
# Covers direct uninstantiated superclasses, grandparent inheritance through
# uninstantiated intermediates, ACC_SUPER rebinding to strict ancestor superclasses
# (including abstract uninstantiated intermediates and java/lang/Object), skipping
# private methods on redirected intermediates, abstract-base + concrete-intermediate
# chains, interface default super-calls, pruning of uncalled siblings, and
# non-instantiation of superclasses across --gc=stw, --gc=none, JAR, and .dex.
# Overrides: MCJ, MCJ_RUNTIME_DIR, JAVA_HOME, MCJ_CACHE_DIR.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
mcj=${MCJ:-$root/build/mcj}
export MCJ_RUNTIME_DIR=${MCJ_RUNTIME_DIR:-$root/src/native/runtime}
work=$(mktemp -d "${TMPDIR:-/tmp}/mcj-rta-super.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
export MCJ_CACHE_DIR=${MCJ_CACHE_DIR:-$work/cache}

jdk=${JAVA_HOME:-}
if [[ -z $jdk || ! -x $jdk/bin/javac ]]; then
    jdk=$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")
fi
test -x "$jdk/bin/javac" || { echo "javac not found" >&2; exit 1; }
javac_cmd=(env -u _JAVA_OPTIONS -u JAVA_TOOL_OPTIONS "$jdk/bin/javac")
java_cmd=(env -u _JAVA_OPTIONS -u JAVA_TOOL_OPTIONS "$jdk/bin/java")
javap_cmd=(env -u _JAVA_OPTIONS -u JAVA_TOOL_OPTIONS "$jdk/bin/javap")
jar_cmd=(env -u _JAVA_OPTIONS -u JAVA_TOOL_OPTIONS "$jdk/bin/jar")

nm_bin=$(command -v llvm-nm || command -v nm)
if [[ -z $nm_bin ]]; then
    for cand in /usr/lib/llvm-*/bin/llvm-nm; do
        [[ -x $cand ]] && nm_bin=$cand
    done
fi
test -x "$nm_bin" || { echo "nm/llvm-nm not found" >&2; exit 1; }

mkdir -p "$work/src/sp" "$work/cls_lib" "$work/cls_main"

cat > "$work/src/sp/UnusedInstType.java" <<'EOF'
package sp;
public final class UnusedInstType {
    public static int marker() { return 1; }
}
EOF

# 1. Direct uninstantiated superclass
cat > "$work/src/sp/DirectBase.java" <<'EOF'
package sp;
public class DirectBase {
    public UnusedInstType unusedField;
    protected int foo() { return 11; }
    public int uncalledDirectSibling() { return -11; }
}
EOF

cat > "$work/src/sp/DirectSub.java" <<'EOF'
package sp;
public class DirectSub extends DirectBase {
    @Override
    public int foo() { return super.foo() + 100; }
}
EOF

# 2. Uninstantiated grandparent through uninstantiated intermediate (no override)
cat > "$work/src/sp/GrandBase.java" <<'EOF'
package sp;
public class GrandBase {
    protected int bar() { return 22; }
    public int uncalledGrandSibling() { return -22; }
}
EOF

cat > "$work/src/sp/MidEmpty.java" <<'EOF'
package sp;
public class MidEmpty extends GrandBase {}
EOF

cat > "$work/src/sp/LeafSub.java" <<'EOF'
package sp;
public class LeafSub extends MidEmpty {
    @Override
    public int bar() { return super.bar() + 200; }
}
EOF

# 3. ACC_SUPER rebinding to strict ancestor superclass (e.g. R8 member rebinding):
#    MySeekBar extends SeekBarStub extends abstract AbsSeekBarStub extends ViewStub.
#    MySeekBar.dsc() is patched to invoke-special ViewStub.dsc() and must retain
#    AbsSeekBarStub.dsc() without instantiating AbsSeekBarStub.
cat > "$work/src/sp/ViewStub.java" <<'EOF'
package sp;
public class ViewStub {
    protected int dsc() { return 1; }
    protected int chained() { return 5; }
    public int uncalledViewSibling() { return -3; }
}
EOF

cat > "$work/src/sp/AbsSeekBarStub.java" <<'EOF'
package sp;
public abstract class AbsSeekBarStub extends ViewStub {
    public UnusedInstType unusedStubField;
    @Override
    protected int dsc() { return 33; }
    @Override
    protected int chained() { return super.chained() + 30; }
    public int uncalledStubSibling() { return -4; }
}
EOF

cat > "$work/src/sp/SeekBarStub.java" <<'EOF'
package sp;
public class SeekBarStub extends AbsSeekBarStub {}
EOF

cat > "$work/src/sp/MySeekBar.java" <<'EOF'
package sp;
public class MySeekBar extends SeekBarStub {
    @Override
    public int dsc() { return super.dsc() + 300; }
    @Override
    public int chained() { return super.chained() + 300; }
}
EOF

# 4. Private method on redirected intermediate must be skipped (target is grandparent).
#    Compiled via separate compilation (JVMS 5.4.5: private does not override protected):
#    PrivSkipMid is compiled against an empty PrivSkipBase stub, then PrivSkipBase gains
#    protected secretVal() and PrivSkipSub executes invokespecial PrivSkipBase.secretVal().
mkdir -p "$work/src_stub/sp" "$work/cls_stub"
cat > "$work/src_stub/sp/PrivSkipBase.java" <<'EOF'
package sp;
public class PrivSkipBase {}
EOF

cat > "$work/src_stub/sp/PrivSkipMid.java" <<'EOF'
package sp;
public class PrivSkipMid extends PrivSkipBase {}
EOF

cat > "$work/src/sp/PrivSkipBase.java" <<'EOF'
package sp;
public class PrivSkipBase {
    protected int secretVal() { return 44; }
}
EOF

cat > "$work/src/sp/PrivSkipMid.java" <<'EOF'
package sp;
public class PrivSkipMid extends PrivSkipBase {
    private int secretVal() { return 999; }
}
EOF

cat > "$work/src/sp/PrivSkipSub.java" <<'EOF'
package sp;
public class PrivSkipSub extends PrivSkipMid {
    @Override
    public int secretVal() { return super.secretVal() + 400; }
}
EOF

# 5. ACC_SUPER rebinding to java/lang/Object (builtin with no ParsedClass)
cat > "$work/src/sp/ObjSuperMid.java" <<'EOF'
package sp;
public class ObjSuperMid {
    @Override
    public String toString() { return "mid-str"; }
    public int uncalledObjMidSibling() { return -5; }
}
EOF

cat > "$work/src/sp/ObjSuperSub.java" <<'EOF'
package sp;
public class ObjSuperSub extends ObjSuperMid {
    @Override
    public String toString() { return super.toString() + "!"; }
}
EOF

# 6. Abstract grandparent + uninstantiated concrete intermediate + instantiated leaf
cat > "$work/src/sp/AbsGrand.java" <<'EOF'
package sp;
public abstract class AbsGrand {
    public abstract int absOp();
}
EOF

cat > "$work/src/sp/ConcreteMid.java" <<'EOF'
package sp;
public class ConcreteMid extends AbsGrand {
    @Override
    public int absOp() { return 77; }
    public int uncalledConcreteMidSibling() { return -7; }
}
EOF

cat > "$work/src/sp/ConcreteLeaf.java" <<'EOF'
package sp;
public class ConcreteLeaf extends ConcreteMid {
    @Override
    public int absOp() { return super.absOp() + 700; }
}
EOF

# 7. Interface default super-calls (inherited superinterface + direct interface)
cat > "$work/src/sp/SuperI.java" <<'EOF'
package sp;
public interface SuperI {
    default int defVal() { return 55; }
    default int uncalledDefaultSibling() { return -6; }
}
EOF

cat > "$work/src/sp/SubI.java" <<'EOF'
package sp;
public interface SubI extends SuperI {}
EOF

cat > "$work/src/sp/DirectI.java" <<'EOF'
package sp;
public interface DirectI {
    default int directDef() { return 66; }
}
EOF

cat > "$work/src/sp/IfaceImpl.java" <<'EOF'
package sp;
public class IfaceImpl implements SubI, DirectI {
    @Override
    public int defVal() { return SubI.super.defVal() + 500; }
    @Override
    public int directDef() { return DirectI.super.directDef() + 600; }
}
EOF

# 8. Private method on own class and on strict superclass (nestmate) must NOT be redirected
cat > "$work/src/sp/NestOuter.java" <<'EOF'
package sp;
public class NestOuter {
    private int ownPriv() { return 88; }
    public static class NestMid extends NestOuter {}
    public static class NestInner extends NestMid {
        private int selfPriv() { return 9; }
        public int run() { return ((NestOuter) this).ownPriv() + selfPriv(); }
    }
}
EOF

cat > "$work/src/sp/Main.java" <<'EOF'
package sp;
public class Main {
    private static void check(String label, Object got, Object want) {
        if (!want.equals(got)) {
            throw new AssertionError(label + ": got=" + got + " want=" + want);
        }
    }
    public static void main(String[] args) {
        boolean isAot = args.length > 0 && "aot".equals(args[0]);
        check("direct", new DirectSub().foo(), 111);
        check("grand", new LeafSub().bar(), 222);
        check("rebound_dsc", new MySeekBar().dsc(), 333);
        check("rebound_chained", new MySeekBar().chained(), 335);
        int pv = new PrivSkipSub().secretVal();
        if (isAot) {
            check("priv_skip", pv, 444);
        } else if (pv != 444 && pv != 1399) {
            throw new AssertionError("priv_skip jvm: " + pv);
        }
        check("obj_super", new ObjSuperSub().toString(), "mid-str!");
        check("abs_concrete", new ConcreteLeaf().absOp(), 777);
        IfaceImpl ii = new IfaceImpl();
        check("iface_inherited", ii.defVal(), 555);
        check("iface_direct", ii.directDef(), 666);
        check("nest_priv", new NestOuter.NestInner().run(), 97);
        System.out.println("RTA_INVOKESPECIAL_OK");
    }
}
EOF

"${javac_cmd[@]}" -encoding UTF-8 --release 17 -d "$work/cls_stub" \
    "$work/src_stub/sp/PrivSkipBase.java"
"${javac_cmd[@]}" -encoding UTF-8 --release 17 -cp "$work/cls_stub" -d "$work/cls_lib" \
    "$work/src/sp/PrivSkipMid.java"
"${javac_cmd[@]}" -encoding UTF-8 --release 17 -d "$work/cls_lib" \
    "$work/src/sp/UnusedInstType.java" \
    "$work/src/sp/DirectBase.java" \
    "$work/src/sp/GrandBase.java" \
    "$work/src/sp/MidEmpty.java" \
    "$work/src/sp/ViewStub.java" \
    "$work/src/sp/AbsSeekBarStub.java" \
    "$work/src/sp/SeekBarStub.java" \
    "$work/src/sp/PrivSkipBase.java" \
    "$work/src/sp/ObjSuperMid.java" \
    "$work/src/sp/AbsGrand.java" \
    "$work/src/sp/ConcreteMid.java" \
    "$work/src/sp/SuperI.java" \
    "$work/src/sp/SubI.java" \
    "$work/src/sp/DirectI.java"

mkdir -p "$work/cls_stub_sub"
"${javac_cmd[@]}" -encoding UTF-8 --release 17 -d "$work/cls_stub_sub" \
    "$work/src/sp/PrivSkipBase.java" \
    "$work/src_stub/sp/PrivSkipMid.java"
"${javac_cmd[@]}" -encoding UTF-8 --release 17 -cp "$work/cls_stub_sub" -d "$work/cls_main" \
    "$work/src/sp/PrivSkipSub.java"
"${javac_cmd[@]}" -encoding UTF-8 --release 17 -cp "$work/cls_lib:$work/cls_main" -d "$work/cls_main" \
    "$work/src/sp/DirectSub.java" \
    "$work/src/sp/LeafSub.java" \
    "$work/src/sp/MySeekBar.java" \
    "$work/src/sp/ObjSuperSub.java" \
    "$work/src/sp/ConcreteLeaf.java" \
    "$work/src/sp/IfaceImpl.java" \
    "$work/src/sp/NestOuter.java" \
    "$work/src/sp/Main.java"

# Rewrite CONSTANT_Methodref class_index entries in selected subclass .class files
# to mimic R8 member rebinding (invokespecial targeting a strict ancestor superclass).
python3 - "$work/cls_main" <<'PY'
import pathlib, struct, sys

def rebind_methodref(path: pathlib.Path, old_owner: str, name: str, desc: str, new_owner: str) -> None:
    data = bytearray(path.read_bytes())
    assert struct.unpack_from(">I", data, 0)[0] == 0xCAFEBABE
    cp_count = struct.unpack_from(">H", data, 8)[0]
    pos = 10
    entries = {}
    utf8 = {}
    cls_map = {}
    nat = {}
    mref_offsets = {}
    idx = 1
    while idx < cp_count:
        tag = data[pos]
        start = pos
        pos += 1
        if tag == 1:
            ln = struct.unpack_from(">H", data, pos)[0]
            pos += 2
            utf8[idx] = data[pos:pos + ln].decode("utf-8")
            pos += ln
        elif tag in (7, 8, 16, 19, 20):
            ref = struct.unpack_from(">H", data, pos)[0]
            if tag == 7:
                cls_map[idx] = ref
            pos += 2
        elif tag in (3, 4):
            pos += 4
        elif tag in (5, 6):
            pos += 8
            entries[idx] = (tag, start)
            idx += 2
            continue
        elif tag in (9, 10, 11, 12, 17, 18):
            a, b = struct.unpack_from(">HH", data, pos)
            if tag == 10:
                mref_offsets[idx] = (pos, a, b)
            elif tag == 12:
                nat[idx] = (a, b)
            pos += 4
        elif tag == 15:
            pos += 3
        else:
            raise ValueError(f"unsupported CP tag {tag} in {path}")
        entries[idx] = (tag, start)
        idx += 1

    new_cls_idx = None
    for ci, ui in cls_map.items():
        if utf8.get(ui) == new_owner:
            new_cls_idx = ci
            break
    extra = bytearray()
    if new_cls_idx is None:
        raw_u = new_owner.encode("utf-8")
        u_idx = cp_count
        new_cls_idx = cp_count + 1
        extra += struct.pack(">BH", 1, len(raw_u)) + raw_u
        extra += struct.pack(">BH", 7, u_idx)
        cp_count += 2

    patched = 0
    for mi, (off, ci, ni) in mref_offsets.items():
        owner_s = utf8.get(cls_map.get(ci, -1), "")
        na, de = nat.get(ni, (-1, -1))
        if owner_s in (old_owner if isinstance(old_owner, tuple) else (old_owner,)) and utf8.get(na) == name and utf8.get(de) == desc:
            struct.pack_into(">H", data, off, new_cls_idx)
            patched += 1
    assert patched == 1, f"expected 1 patch for {old_owner}.{name}{desc} in {path}, got {patched}"

    if extra:
        struct.pack_into(">H", data, 8, cp_count)
        data = data[:pos] + extra + data[pos:]
    path.write_bytes(data)

root = pathlib.Path(sys.argv[1]) / "sp"
rebind_methodref(root / "MySeekBar.class", "sp/SeekBarStub", "dsc", "()I", "sp/ViewStub")
rebind_methodref(root / "MySeekBar.class", "sp/SeekBarStub", "chained", "()I", "sp/ViewStub")
rebind_methodref(root / "PrivSkipSub.class", ("sp/PrivSkipMid", "sp/PrivSkipBase"), "secretVal", "()I", "sp/PrivSkipBase")
rebind_methodref(root / "ObjSuperSub.class", "sp/ObjSuperMid", "toString", "()Ljava/lang/String;", "java/lang/Object")
PY

# Confirm bytecode really carries the rebound invokespecial targets
"${javap_cmd[@]}" -c -p "$work/cls_main/sp/MySeekBar.class" | grep -q 'invokespecial.*sp/ViewStub\.dsc:()I'
"${javap_cmd[@]}" -c -p "$work/cls_main/sp/PrivSkipSub.class" | grep -q 'invokespecial.*sp/PrivSkipBase\.secretVal:()I'
"${javap_cmd[@]}" -c -p "$work/cls_main/sp/ObjSuperSub.class" | grep -q 'invokespecial.*java/lang/Object\.toString:()Ljava/lang/String;'
echo "Bytecode rebinding verified"

"${jar_cmd[@]}" cf "$work/lib.jar" -C "$work/cls_lib" .
"${jar_cmd[@]}" cf "$work/app.jar" -C "$work/cls_main" .

# JVM baseline (with bytecode verifier enabled)
out=$("${java_cmd[@]}" -Xverify:all -cp "$work/app.jar:$work/lib.jar" sp.Main)
[[ "$out" == "RTA_INVOKESPECIAL_OK" ]] || { echo "FAIL JVM: $out" >&2; exit 1; }
echo "JVM baseline OK"

check_pruned_syms() {
    local bin=$1
    local syms
    syms=$("$nm_bin" "$bin")
    for bad in \
        uncalledDirectSibling \
        uncalledGrandSibling \
        uncalledViewSibling \
        uncalledStubSibling \
        uncalledObjMidSibling \
        uncalledConcreteMidSibling \
        uncalledDefaultSibling \
        UnusedInstType; do
        if grep -q "$bad" <<<"$syms"; then
            echo "FAIL: $bad should be pruned from $bin" >&2
            exit 1
        fi
    done
    # PrivSkipMid.secretVal is private on the redirected intermediate and must be pruned
    if grep -q 'PrivSkipMid.*secretVal' <<<"$syms"; then
        echo "FAIL: PrivSkipMid.secretVal should be pruned from $bin" >&2
        exit 1
    fi
}

# JAR + --shake-methods across stw & none
for gc in stw none; do
    "$mcj" aot --no-android --shake-methods --gc="$gc" -O1 \
        -cp "$work/lib.jar" --main sp.Main "$work/app.jar" \
        -o "$work/app_${gc}"
    out=$("$work/app_${gc}" aot)
    [[ "$out" == "RTA_INVOKESPECIAL_OK" ]] || { echo "FAIL AOT JAR ($gc): $out" >&2; exit 1; }
    check_pruned_syms "$work/app_${gc}"
    echo "AOT JAR --shake-methods ($gc) OK"
done

# Confirm via emitted LLVM IR that uninstantiated superclasses did not pull UnusedInstType
"$mcj" aot --no-android --shake-methods --gc=stw -O1 \
    -cp "$work/lib.jar" --main sp.Main "$work/app.jar" \
    --emit-llvm -o "$work/app.ll"
if grep -q 'g_ci_sp_sUnusedInstType' "$work/app.ll"; then
    echo "FAIL: UnusedInstType retained (superclass was marked instantiated)" >&2
    exit 1
fi
grep -q 'AbsSeekBarStub.*dsc' "$work/app.ll"
echo "IR non-instantiation check OK"

# DEX input (mcj dex -> mcj aot) across stw & none
"$mcj" dex "$work/cls_lib" -o "$work/lib.dex"
"$mcj" dex "$work/cls_main" -o "$work/app.dex"
for gc in stw none; do
    "$mcj" aot --no-android --shake-methods --gc="$gc" -O1 \
        -cp "$work/lib.dex" --main sp.Main "$work/app.dex" \
        -o "$work/dex_${gc}"
    out=$("$work/dex_${gc}" aot)
    [[ "$out" == "RTA_INVOKESPECIAL_OK" ]] || { echo "FAIL AOT DEX ($gc): $out" >&2; exit 1; }
    check_pruned_syms "$work/dex_${gc}"
    echo "AOT DEX --shake-methods ($gc) OK"
done

echo "RTA_INVOKESPECIAL_TESTS_PASSED"
