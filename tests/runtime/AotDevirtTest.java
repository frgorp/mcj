import java.util.function.Function;
import java.util.function.IntSupplier;
import java.util.function.Supplier;

// Regression tests for wide-hierarchy devirtualization, IndyLambda method-reference
// devirtualization, sealed leaf-class pointer checks, cached string literal phi,
// and lazy-frame initialization with clinit and CP_STRING.
public class AotDevirtTest {
    static abstract class Node {
        int val;
        Node(int v) { this.val = v; }
        int tag() { return 1; }
        boolean isSpecial() { return false; }
        boolean isSubtree() { return false; }
        int readVal() { return val; }
    }

    // 20 concrete subclasses (> 16) to exercise lifting the concrete-subtype cap.
    static class N01 extends Node { N01(int v) { super(v); } }
    static class N02 extends Node { N02(int v) { super(v); } }
    static class N03 extends Node { N03(int v) { super(v); } }
    static class N04 extends Node { N04(int v) { super(v); } }
    static class N05 extends Node { N05(int v) { super(v); } }
    static class N06 extends Node { N06(int v) { super(v); } }
    static class N07 extends Node { N07(int v) { super(v); } }
    static class N08 extends Node { N08(int v) { super(v); } }
    static class N09 extends Node { N09(int v) { super(v); } }
    static class N10 extends Node { N10(int v) { super(v); } }
    static class N11 extends Node { N11(int v) { super(v); } }
    static class N12 extends Node { N12(int v) { super(v); } }
    static class N13 extends Node { N13(int v) { super(v); } }
    static class N14 extends Node { N14(int v) { super(v); } }
    static class N15 extends Node { N15(int v) { super(v); } }
    static class N16 extends Node { N16(int v) { super(v); } }
    static class N17 extends Node { N17(int v) { super(v); } }
    static class SpecialNode extends Node {
        SpecialNode(int v) { super(v); }
        @Override boolean isSpecial() { return true; }
        @Override int readVal() { return val * 10; }
    }
    // Contiguous subtree override (parent + two leaves).
    static class SubBase extends Node {
        SubBase(int v) { super(v); }
        @Override boolean isSubtree() { return true; }
    }
    static class SubA extends SubBase { SubA(int v) { super(v); } }
    static class SubB extends SubBase { SubB(int v) { super(v); } }
    // Subtree override with a grandchild overriding back to a third impl.
    static class SubC extends SubBase {
        SubC(int v) { super(v); }
        @Override int readVal() { return val * 100; }
    }

    // Interface implemented by both concrete classes and a lambda (must keep vdisp).
    interface Picker {
        int pick(int x);
    }
    static class AddPicker implements Picker {
        @Override public int pick(int x) { return x + 7; }
    }

    // Sealed-leaf and non-leaf interface with interleaved overrides (4 classes, 2 impls).
    interface Op {
        default int code() { return 10; }
    }
    interface AltOp extends Op {
        @Override default int code() { return 20; }
    }
    static class Op1 implements Op {}
    static class Op2 implements AltOp {}
    static class Op3 implements Op {}
    static class Op4 implements AltOp {}

    // Interface with no lambda implementors and a single override.
    interface MonoIf {
        default int kind() { return 3; }
    }
    static class M1 implements MonoIf {}
    static class M2 implements MonoIf {}
    static class M3 implements MonoIf { @Override public int kind() { return 9; } }

    // Monomorphic receiver for IndyLambda method reference.
    static class Accum {
        int total;
        void add(int x) { total += x; }
        int get() { return total; }
    }

    // Sealed leaf class for range.count == 1 exact-pointer cast/instanceof.
    static class LeafA {
        final String s;
        LeafA(String s) { this.s = s; }
    }
    static class LeafB {}

    // Non-trivial clinit + nothrow static helper for lazy-frame test.
    static class LazyHelper {
        static final Object LOCK = new Object();
        static final int BASE = LOCK != null ? 41 : 0;
        static int addOne(int x) { return x + 1; }
    }

    static class FailingClinit {
        static final int VAL = boom();
        static int boom() {
            throw new IllegalStateException("clinit-fail");
        }
    }

    static int lazyCallClinit(int x) {
        return LazyHelper.addOne(x) + LazyHelper.BASE;
    }

    static int lazyReadFailingClinit() {
        return FailingClinit.VAL;
    }

    static String lazyStringLit() {
        return "cached-devirt-literal";
    }

    static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    static int sumTags(Node[] nodes) {
        int s = 0;
        for (Node n : nodes) s += n.tag();
        return s;
    }

    static int countSpecial(Node[] nodes) {
        int s = 0;
        for (Node n : nodes) if (n.isSpecial()) s++;
        return s;
    }

    static int countSubtree(Node[] nodes) {
        int s = 0;
        for (Node n : nodes) if (n.isSubtree()) s++;
        return s;
    }

    static int sumVals(Node[] nodes) {
        int s = 0;
        for (Node n : nodes) s += n.readVal();
        return s;
    }

    static LeafA castLeaf(Object o) {
        return (LeafA) o;
    }

    static boolean isLeaf(Object o) {
        return o instanceof LeafA;
    }

    static int applyPicker(Picker p, int x) {
        return p.pick(x);
    }

    static int applyMonoIf(MonoIf m) {
        return m.kind();
    }

    public static void main(String[] args) throws Exception {
        Node[] nodes = new Node[] {
            new N01(1), new N02(1), new N03(1), new N04(1), new N05(1),
            new N06(1), new N07(1), new N08(1), new N09(1), new N10(1),
            new N11(1), new N12(1), new N13(1), new N14(1), new N15(1),
            new N16(1), new N17(1),
            new SpecialNode(2),
            new SubBase(1), new SubA(1), new SubB(1), new SubC(3)
        };
        check(sumTags(nodes) == 22, "sumTags");
        check(countSpecial(nodes) == 1, "countSpecial");
        check(countSubtree(nodes) == 4, "countSubtree");
        check(sumVals(nodes) == 17 + 20 + 3 + 300, "sumVals");

        // IndyLambda method refs on monomorphic, bimorphic, and polymorphic receivers.
        Accum acc = new Accum();
        Function<Integer, Integer> addRef = v -> { acc.add(v); return acc.get(); };
        IntSupplier getRef = acc::get;
        check(addRef.apply(5) == 5 && getRef.getAsInt() == 5, "accum mono ref");

        Function<Node, Boolean> specRef = Node::isSpecial;
        Function<Node, Boolean> subRef = Node::isSubtree;
        Function<Node, Integer> tagRef = Node::tag;
        check(!specRef.apply(nodes[0]) && specRef.apply(nodes[17]), "specRef");
        check(!subRef.apply(nodes[17]) && subRef.apply(nodes[19]) && subRef.apply(nodes[21]), "subRef");
        check(tagRef.apply(nodes[0]) == 1 && tagRef.apply(nodes[21]) == 1, "tagRef");
        boolean gotNpe = false;
        try {
            tagRef.apply(null);
        } catch (NullPointerException e) {
            gotNpe = true;
        }
        check(gotNpe, "tagRef null NPE");

        // Interface with lambda implementor must still dispatch to lambda.
        check(applyPicker(new AddPicker(), 3) == 10, "picker class");
        check(applyPicker(x -> x * 4, 3) == 12, "picker lambda");

        // Interface with interleaved 2-impl overrides.
        Op[] ops = new Op[] { new Op1(), new Op2(), new Op3(), new Op4() };
        int opSum = 0;
        for (Op o : ops) opSum += o.code();
        check(opSum == 60, "interleaved opSum");

        // Interface without lambdas (3 classes, 2 impls).
        check(applyMonoIf(new M1()) == 3 && applyMonoIf(new M2()) == 3 && applyMonoIf(new M3()) == 9, "monoIf");

        // Sealed leaf-class range.count == 1 exact-pointer cast/instanceof.
        Object la = new LeafA("ok");
        Object lb = new LeafB();
        check(isLeaf(la) && !isLeaf(lb) && !isLeaf(null) && !isLeaf("str"), "isLeaf");
        check(castLeaf(la) == la && castLeaf(null) == null, "castLeaf ok/null");
        boolean gotCce = false;
        try {
            castLeaf(lb);
        } catch (ClassCastException e) {
            gotCce = true;
        }
        check(gotCce, "castLeaf CCE");

        // Lazy-frame clinit & CP_STRING + concurrent cached string identity.
        check(lazyCallClinit(5) == 47, "lazyCallClinit first");
        check(lazyCallClinit(6) == 48, "lazyCallClinit second");
        String s0 = lazyStringLit();
        check("cached-devirt-literal".equals(s0) && lazyStringLit() == s0, "lazyStringLit cached");

        final String[] raceOut = new String[4];
        Thread[] threads = new Thread[4];
        for (int i = 0; i < threads.length; i++) {
            final int idx = i;
            Supplier<String> sup = () -> "concurrent-phi-literal";
            threads[i] = new Thread(() -> raceOut[idx] = sup.get());
            threads[i].start();
        }
        for (Thread t : threads) t.join();
        for (String r : raceOut) check("concurrent-phi-literal".equals(r) && r == raceOut[0], "concurrent lit");

        // Failing clinit inside lazy-frame method must preserve stack frame and throw EIIE.
        boolean gotEiie = false;
        boolean sawCallerFrame = false;
        try {
            lazyReadFailingClinit();
        } catch (ExceptionInInitializerError e) {
            gotEiie = true;
            for (StackTraceElement ste : e.getStackTrace()) {
                if ("AotDevirtTest".equals(ste.getClassName()) && "lazyReadFailingClinit".equals(ste.getMethodName()) &&
                    ste.getLineNumber() > 0) {
                    sawCallerFrame = true;
                }
            }
        }
        check(gotEiie, "failing clinit EIIE");
        check(sawCallerFrame, "failing clinit stack frame");

        System.out.println("AOT_DEVIRT_OK");
    }
}
