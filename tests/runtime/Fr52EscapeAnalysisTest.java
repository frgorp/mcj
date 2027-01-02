import java.io.Serializable;
import java.lang.ref.WeakReference;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.Iterator;
import java.util.Objects;
import java.util.Optional;
import java.util.function.Function;

public class Fr52EscapeAnalysisTest {
    static final class Pair {
        int a;
        int b;

        Pair(int a, int b) {
            this.a = a;
            this.b = b;
        }

        int sum() {
            return a + b;
        }
    }

    static final class Holder {
        long pad;
        String s;
        int tag;

        Holder(long pad, String s, int tag) {
            this.pad = pad;
            this.s = s;
            this.tag = tag;
        }
    }

    static final class StrIter implements Iterator<String> {
        private final String[] items;
        private int idx;

        StrIter(String[] items) {
            this.items = items;
            this.idx = 0;
        }

        @Override
        public boolean hasNext() {
            return idx < items.length;
        }

        @Override
        public String next() {
            return items[idx++];
        }
    }

    interface GoodOp {
        int apply(Pair p);
    }

    static final class AddOp implements GoodOp {
        @Override
        public int apply(Pair p) {
            return p.a + p.b;
        }
    }

    static final class MulOp implements GoodOp {
        @Override
        public int apply(Pair p) {
            return p.a * p.b;
        }
    }

    interface MixedOp {
        int apply(Pair p);
    }

    static final class SafeOp implements MixedOp {
        @Override
        public int apply(Pair p) {
            return p.a - p.b;
        }
    }

    static Pair leakedMixed;
    static Pair leakedStatic;

    static final class LeakOp implements MixedOp {
        @Override
        public int apply(Pair p) {
            leakedMixed = p;
            return p.a;
        }
    }

    static final class FieldSink {
        Pair p;
    }

    static final class MyEx extends RuntimeException {
        final int code;

        MyEx(int code) {
            super("ex");
            this.code = code;
        }
    }

    static boolean clinitRan;

    static final class ClinitProbe {
        static {
            clinitRan = true;
        }

        int v;

        ClinitProbe(int v) {
            this.v = v;
        }
    }

    static final class MedObj {
        long f0, f1, f2, f3, f4, f5, f6, f7, f8, f9;
        long f10, f11, f12, f13, f14, f15, f16, f17, f18, f19;
    }

    static final class BigObj {
        long f0, f1, f2, f3, f4, f5, f6, f7, f8, f9;
        long f10, f11, f12, f13, f14, f15, f16, f17, f18, f19;
        long f20, f21, f22, f23, f24, f25, f26, f27, f28, f29;
        long f30, f31, f32, f33;
    }

    static void check(boolean cond, String msg) {
        if (!cond) {
            throw new AssertionError("FAIL: " + msg);
        }
    }

    static int sumVarargs(Object... args) {
        int total = args.length;
        for (int i = 0; i < args.length; i++) {
            Object o = args[i];
            if (o instanceof String) {
                total += ((String) o).length();
            } else if (o instanceof Pair) {
                total += ((Pair) o).a;
            }
        }
        return total;
    }

    static long useAfterLong(long x, Pair p) {
        return x + p.a * 3L + p.b;
    }

    static long hotPairs(int n) {
        long acc = 0;
        for (int i = 0; i < n; i++) {
            Pair p = new Pair(i, i * 3);
            acc += p.sum() + p.a;
        }
        return acc;
    }

    static long hotIter(int n, String[] items) {
        long acc = 0;
        for (int i = 0; i < n; i++) {
            Iterator<String> it = new StrIter(items);
            while (it.hasNext()) {
                acc += it.next().length();
            }
        }
        return acc;
    }

    static long hotVarargs(int n) {
        long acc = 0;
        String s0 = "a";
        String s1 = "bc";
        String s2 = "def";
        for (int i = 0; i < n; i++) {
            acc += sumVarargs(s0, s1, s2);
            acc += sumVarargs();
        }
        return acc;
    }

    static long hotPrimArrays(int n) {
        long acc = 0;
        for (int i = 0; i < n; i++) {
            int[] ia = new int[4];
            ia[0] = i;
            ia[3] = i + 1;
            long[] ja = new long[2];
            ja[1] = i * 2L;
            byte[] ba = new byte[4];
            ba[2] = (byte) -5;
            boolean[] za = new boolean[3];
            za[1] = (i & 1) == 0;
            char[] ca = new char[2];
            ca[0] = 'A';
            short[] sa = new short[2];
            sa[1] = -3;
            float[] fa = new float[2];
            fa[0] = 2.0f;
            double[] da = new double[2];
            da[1] = 3.0;
            int[] emptyI = new int[0];
            Object[] emptyO = new Object[0];
            acc += ia[0] + ia[3] + ja[1] + ba[2] + (za[1] ? 1 : 0) + ca[0] + sa[1]
                    + (int) fa[0] + (int) da[1] + ia.length + emptyI.length + emptyO.length;
        }
        return acc;
    }

    static long hotCustomObjArray(int n) {
        long acc = 0;
        for (int i = 0; i < n; i++) {
            Pair[] arr = new Pair[2];
            arr[0] = new Pair(i, 1);
            arr[1] = new Pair(i + 2, 3);
            acc += arr[0].a + arr[1].b + arr.length;
        }
        return acc;
    }

    static void gcStress() {
        for (int i = 0; i < 200; i++) {
            String s = new StringBuilder().append("k").append(i).toString();
            Holder h = new Holder(i * 100L, s, i);
            Object[] arr = new Object[] { s, "tag" };
            if ((i & 31) == 0) {
                System.gc();
            }
            byte[] churn = new byte[4096];
            churn[0] = (byte) i;
            String expected = "k" + i;
            check(expected.equals(h.s), "holder string survived GC at " + i);
            check(expected.equals(arr[0]), "stack obj array string survived GC at " + i);
            check(h.tag == i && h.pad == i * 100L, "holder primitives intact");
            check(churn[0] == (byte) i, "churn intact");
        }
    }

    static long polymorphicTest(int n) {
        GoodOp g0 = new AddOp();
        GoodOp g1 = new MulOp();
        MixedOp m0 = new SafeOp();
        MixedOp m1 = new LeakOp();
        long acc = 0;
        for (int i = 0; i < n; i++) {
            GoodOp g = ((i & 1) == 0) ? g0 : g1;
            acc += g.apply(new Pair(i, 5));
            MixedOp m = ((i & 1) == 0) ? m0 : m1;
            acc += m.apply(new Pair(i, 7));
        }
        check(leakedMixed != null && leakedMixed.a == n - 1 && leakedMixed.b == 7, "mixed poly escape");
        return acc;
    }

    static Pair makePair(int a, int b) {
        return new Pair(a, b);
    }

    static void storeIntoField(FieldSink sink, int a, int b) {
        sink.p = new Pair(a, b);
    }

    static void storeIntoStatic(int a, int b) {
        leakedStatic = new Pair(a, b);
    }

    static void storeIntoArray(Object[] out, int a, int b) {
        out[0] = new Pair(a, b);
    }

    static long clobberStack(int depth) {
        if (depth <= 0) return 0;
        long a = depth * 17L;
        long b = depth * 31L;
        long c = depth * 47L;
        return a + b + c + clobberStack(depth - 1);
    }

    static long recurseCap(int depth) {
        MedObj m0 = new MedObj();
        MedObj m1 = new MedObj();
        MedObj m2 = new MedObj();
        MedObj m3 = new MedObj();
        MedObj m4 = new MedObj();
        MedObj m5 = new MedObj();
        MedObj m6 = new MedObj();
        MedObj m7 = new MedObj();
        m0.f0 = depth;
        m1.f1 = depth + 1;
        m2.f2 = depth + 2;
        m3.f3 = depth + 3;
        m4.f4 = depth + 4;
        m5.f5 = depth + 5;
        m6.f6 = depth + 6;
        m7.f7 = depth + 7;
        long v = m0.f0 + m1.f1 + m2.f2 + m3.f3 + m4.f4 + m5.f5 + m6.f6 + m7.f7;
        return (depth <= 0) ? v : v + recurseCap(depth - 1);
    }

    static int touchClinit() {
        ClinitProbe p = new ClinitProbe(42);
        return p.v;
    }

    static void negativeEscapes() {
        Pair ret = makePair(11, 22);
        FieldSink sink = new FieldSink();
        storeIntoField(sink, 33, 44);
        storeIntoStatic(55, 66);
        Object[] arr = new Object[1];
        storeIntoArray(arr, 77, 88);
        long clob = clobberStack(48);
        check(clob != 0, "clobber");
        check(ret.a == 11 && ret.b == 22, "returned pair");
        check(sink.p != null && sink.p.a == 33 && sink.p.b == 44, "putfield pair");
        check(leakedStatic != null && leakedStatic.a == 55 && leakedStatic.b == 66, "putstatic pair");
        Pair ap = (Pair) arr[0];
        check(ap != null && ap.a == 77 && ap.b == 88, "aastore pair");

        int caught = 0;
        try {
            throw new MyEx(123);
        } catch (MyEx e) {
            caught = e.code;
        }
        check(caught == 123, "athrow");

        Pair lock = new Pair(88, 0);
        synchronized (lock) {
            lock.b = 9;
        }
        check(lock.b == 9, "synchronized");

        Pair prev = null;
        for (int i = 0; i < 64; i++) {
            Pair cur = new Pair(i, i * 2);
            if (prev != null) {
                check(prev != cur, "loop-carried distinct at " + i);
                check(prev.a == i - 1 && prev.b == (i - 1) * 2, "loop-carried prev at " + i);
                check(cur.a == i && cur.b == i * 2, "loop-carried cur at " + i);
            }
            prev = cur;
        }

        Pair p1 = new Pair(1, 2);
        Pair p2 = new Pair(1, 2);
        int h1 = System.identityHashCode(p1);
        int h2 = System.identityHashCode(p2);
        check(h1 == System.identityHashCode(p1) && h2 == System.identityHashCode(p2), "identityHashCode stable");

        Pair wp = new Pair(99, 100);
        WeakReference<Pair> wr = new WeakReference<Pair>(wp);
        Pair got = wr.get();
        check(got == wp && got.a == 99 && got.b == 100, "WeakReference");

        int mergedSum = 0;
        for (int i = 0; i < 10; i++) {
            Pair maybe = null;
            if ((i & 1) == 0) {
                maybe = new Pair(i, 1);
            }
            if (maybe != null) {
                mergedSum += maybe.sum();
            }
            Pair chosen = ((i & 1) == 0) ? new Pair(i, 2) : new Pair(i, 3);
            mergedSum += chosen.sum();
        }
        check(mergedSum == 25 + 45 + 25, "phi merge sum: " + mergedSum);

        Pair lastTry = null;
        try {
            for (int i = 0; i < 5; i++) {
                lastTry = new Pair(i, i + 10);
                if (i == 3) {
                    throw new MyEx(3);
                }
            }
        } catch (MyEx e) {
            check(lastTry != null && lastTry.a == 3 && lastTry.b == 13, "try/catch live local");
        }

        BigObj big = new BigObj();
        big.f0 = 7;
        big.f33 = 9;
        long[] bigArr = new long[40];
        bigArr[39] = 11;
        check(big.f0 + big.f33 + bigArr[39] == 27, "oversized");

        boolean negCaught = false;
        int neg = -1;
        try {
            int[] bad = new int[neg];
            check(bad.length == 0, "unreachable");
        } catch (NegativeArraySizeException e) {
            negCaught = true;
        }
        check(negCaught, "negative array size");

        check(!clinitRan, "clinit not yet run");
        check(touchClinit() == 42 && clinitRan, "clinit preserved");

        long longArgAcc = 0;
        for (int i = 0; i < 1000; i++) {
            longArgAcc += useAfterLong(i * 10L, new Pair(i, 2));
        }
        check(longArgAcc == 1000L * 999L * 13L / 2L + 2000L, "long param before ref param");
    }

    static abstract class SealedBase {
        final int readPair(Pair p) {
            return p.a + p.b * 2;
        }

        abstract int tag();
    }

    static final class SealedSubA extends SealedBase {
        @Override
        int tag() {
            return 1;
        }
    }

    static final class SealedSubB extends SealedBase {
        @Override
        int tag() {
            return 2;
        }
    }

    static final class Node {
        int v;
        Node next;

        Node(int v) {
            this.v = v;
        }
    }

    static Object leakedEvil;

    static final class EvilKey {
        final int id;

        EvilKey(int id) {
            this.id = id;
        }

        @Override
        public int hashCode() {
            leakedEvil = this;
            return id;
        }
    }

    static final class LeakyFn implements Function<String, String> {
        static Function<String, String> leaked;

        @Override
        public String apply(String s) {
            leaked = this;
            return s;
        }
    }

    static Runnable leakedRunnable;
    static Pair leakedFromLambda;
    static Pair leakedReqNonNull;

    static int applyFn(Function<String, String> fn, String s) {
        return fn.apply(s).length();
    }

    static void runNow(Runnable r) {
        r.run();
    }

    static int invokePairAndRun(int base, int x) {
        int[] box = new int[1];
        runNow(() -> box[0] = base + x);
        return box[0];
    }

    static long hotLambdas(int n, String s) {
        long acc = 0;
        for (int i = 0; i < n; i++) {
            final String captured = s;
            final int k = i & 7;
            acc += applyFn(in -> (k == 0) ? in : captured, s);
            acc += invokePairAndRun(i, k);
        }
        return acc;
    }

    static Runnable makeEscapingLambda(int val) {
        int[] box = new int[] { val };
        return () -> box[0] += 1;
    }

    static void leakPairInsideLambda(int v) {
        Pair p = new Pair(v, v + 1);
        runNow(() -> leakedFromLambda = p);
    }

    static Pair[] makeEscapingPairArray(int a, int b) {
        return new Pair[] { new Pair(a, b) };
    }

    static Pair makeEscapingPairViaArray(int a, int b) {
        Pair[] arr = new Pair[] { new Pair(a, b) };
        return arr[0];
    }

    static Pair makeEscapingPairViaField(int a, int b) {
        FieldSink w = new FieldSink();
        w.p = new Pair(a, b);
        return w.p;
    }

    static long localContainers(int n) {
        long acc = 0;
        for (int i = 0; i < n; i++) {
            Pair[] arr = new Pair[] { new Pair(i, 1), new Pair(i, 2) };
            acc += arr[0].a + arr[1].b;
            FieldSink w = new FieldSink();
            w.p = new Pair(i, 3);
            acc += w.p.a + w.p.b;
        }
        return acc;
    }

    static long manyLocals72(int n) {
        long l0 = n, l1 = n + 1, l2 = n + 2, l3 = n + 3, l4 = n + 4, l5 = n + 5;
        long l6 = n + 6, l7 = n + 7, l8 = n + 8, l9 = n + 9, l10 = n + 10, l11 = n + 11;
        long l12 = n + 12, l13 = n + 13, l14 = n + 14, l15 = n + 15, l16 = n + 16, l17 = n + 17;
        long l18 = n + 18, l19 = n + 19, l20 = n + 20, l21 = n + 21, l22 = n + 22, l23 = n + 23;
        long l24 = n + 24, l25 = n + 25, l26 = n + 26, l27 = n + 27, l28 = n + 28, l29 = n + 29;
        long l30 = n + 30, l31 = n + 31, l32 = n + 32, l33 = n + 33, l34 = n + 34, l35 = n + 35;
        Pair p = new Pair(n, 7);
        long sum = l0 + l1 + l2 + l3 + l4 + l5 + l6 + l7 + l8 + l9 + l10 + l11
                + l12 + l13 + l14 + l15 + l16 + l17 + l18 + l19 + l20 + l21 + l22 + l23
                + l24 + l25 + l26 + l27 + l28 + l29 + l30 + l31 + l32 + l33 + l34 + l35;
        return sum + p.sum();
    }

    static long reqNonNullAndFinal(int n) {
        SealedBase sb0 = new SealedSubA();
        SealedBase sb1 = new SealedSubB();
        long acc = 0;
        for (int i = 0; i < n; i++) {
            Pair p = new Pair(i, 4);
            Objects.requireNonNull(p);
            Pair p2 = Objects.requireNonNull(new Pair(i, 2), () -> "missing");
            SealedBase sb = ((i & 1) == 0) ? sb0 : sb1;
            acc += sb.readPair(p) + p2.a;
        }
        return acc;
    }

    static long capDemoteContainer(int x) {
        MedObj m0 = new MedObj();
        MedObj m1 = new MedObj();
        MedObj m2 = new MedObj();
        MedObj m3 = new MedObj();
        MedObj m4 = new MedObj();
        m0.f0 = x;
        m1.f0 = x + 1;
        m2.f0 = x + 2;
        m3.f0 = x + 3;
        m4.f0 = x + 4;
        Pair child = new Pair(x, x + 5);
        Object[] over = new Object[10]; // 56 + 80 = 136 -> 144 B (960 + 144 > 1024 -> heap)
        over[0] = child;
        return m0.f0 + m1.f0 + m2.f0 + m3.f0 + m4.f0 + ((Pair) over[0]).b;
    }

    interface SerRunnable extends Runnable, Serializable {
    }

    static void phase1bChecks() {
        long h = hotLambdas(10000, "hello");
        check(h > 0, "hotLambdas");

        LeakyFn lf = new LeakyFn();
        check(applyFn(lf, "ok") == 2 && LeakyFn.leaked == lf, "LeakyFn through lambda_safe helper");

        leakedRunnable = makeEscapingLambda(10);
        leakPairInsideLambda(77);
        leakedReqNonNull = Objects.requireNonNull(new Pair(21, 22));
        Pair[] escArr = makeEscapingPairArray(7, 8);
        Pair escViaArr = makeEscapingPairViaArray(9, 10);
        Pair escViaField = makeEscapingPairViaField(11, 12);
        HashMap<Object, String> map = new HashMap<Object, String>();
        map.put("k", "v");
        check(map.get(new EvilKey(55)) == null, "EvilKey absent");
        ArrayList<Pair> added = new ArrayList<Pair>();
        Collections.addAll(added, new Pair(31, 32));
        long clob = clobberStack(48);
        check(clob != 0, "clobber1b");
        leakedRunnable.run();
        check(leakedFromLambda != null && leakedFromLambda.a == 77 && leakedFromLambda.b == 78, "lambda captured leak");
        check(leakedReqNonNull.a == 21 && leakedReqNonNull.b == 22, "requireNonNull leak");
        check(escArr[0].a == 7 && escArr[0].b == 8, "escaping pair array");
        check(escViaArr.a == 9 && escViaArr.b == 10, "escaping pair via array");
        check(escViaField.a == 11 && escViaField.b == 12, "escaping pair via field");
        check(leakedEvil instanceof EvilKey && ((EvilKey) leakedEvil).id == 55, "EvilKey hashCode leak");
        check(added.size() == 1 && added.get(0).a == 31 && added.get(0).b == 32, "Collections.addAll elem");

        Pair[] loopArr = new Pair[4];
        for (int i = 0; i < 4; i++) {
            loopArr[i] = new Pair(i, i * 10);
        }
        check(loopArr[0] != loopArr[1] && loopArr[1] != loopArr[2], "loop-populated distinct");
        check(loopArr[0].a == 0 && loopArr[1].a == 1 && loopArr[2].a == 2 && loopArr[3].b == 30, "loop-populated vals");

        Node cyc = new Node(42);
        cyc.next = cyc;
        check(cyc.next.v == 42, "cyclic putfield");

        int[] serBox = new int[] { 5 };
        SerRunnable sr = () -> serBox[0] += 3;
        runNow(sr);
        check(serBox[0] == 8, "serializable lambda");

        String[] words = new String[] { "ccc", "a", "bb" };
        final int sign = 1;
        Arrays.sort(words, (x, y) -> sign * (x.length() - y.length()));
        check("a".equals(words[0]) && "bb".equals(words[1]) && "ccc".equals(words[2]), "Arrays.sort lambda");

        ArrayList<String> list = new ArrayList<String>();
        list.add("ab");
        list.add("cde");
        int[] lenSum = new int[1];
        list.forEach(w -> lenSum[0] += w.length());
        check(lenSum[0] == 5, "forEach lambda + int[1]");

        final String suffix = "!";
        String optRes = Optional.of("hi").map(v -> v + suffix).orElse("no");
        check("hi!".equals(optRes), "Optional.map lambda");

        int hc = Objects.hash("a", "b");
        check(hc == Objects.hash("a", "b"), "Objects.hash varargs");
        check("x-y".equals(String.format("%s-%s", "x", "y")), "String.format varargs");

        check(manyLocals72(10) == 1007, "manyLocals72");
        check(capDemoteContainer(3) == 33, "capDemoteContainer");

        String npeMsg = new StringBuilder().append("n").append("pe").toString();
        boolean caughtNpe = false;
        try {
            Objects.requireNonNull(null, npeMsg);
        } catch (NullPointerException e) {
            caughtNpe = npeMsg.equals(e.getMessage());
        }
        check(caughtNpe, "requireNonNull msg preserved");
    }

    static final class TwoBox {
        FieldSink a;
        FieldSink b;

        void setA(FieldSink x) {
            this.a = x;
        }

        void setAAndThrow(FieldSink x) {
            this.a = x;
            throw new RuntimeException("boom");
        }
    }

    static final class NestedBox {
        NestedBox p;
        NestedBox q;
        Pair val;
    }

    static final FieldSink globalSinkC1 = new FieldSink();
    static final NestedBox globalNestedC1 = new NestedBox();
    static Node globalNodeC2;
    static final ArrayList<Object> globalListC2 = new ArrayList<Object>();
    static Pair globalPairC3;

    static void setZeroSink(FieldSink[] arr, FieldSink x) {
        arr[0] = x;
    }

    static void c1aCalleeWrite() {
        TwoBox h = new TwoBox();
        h.setA(globalSinkC1);
        h.b = new FieldSink();
        FieldSink alias = h.a;
        alias.p = new Pair(101, 202);
    }

    static void c1aArrayWrite() {
        FieldSink[] a = new FieldSink[2];
        setZeroSink(a, globalSinkC1);
        a[1] = new FieldSink();
        FieldSink alias = a[0];
        alias.p = new Pair(103, 204);
    }

    static void c1aLambdaWrite() {
        TwoBox h = new TwoBox();
        runNow(() -> h.a = globalSinkC1);
        h.b = new FieldSink();
        FieldSink alias = h.a;
        alias.p = new Pair(105, 206);
    }

    static void c1bMultiCandWrite() {
        NestedBox w = new NestedBox();
        NestedBox b0 = new NestedBox();
        NestedBox b1 = new NestedBox();
        w.p = b0;
        w.q = b1;
        NestedBox m = w.p;
        m.p = globalNestedC1;
        b0.q = new NestedBox();
        b0.p.val = new Pair(107, 208);
    }

    static void leakNext(Node n) {
        globalNodeC2 = n.next;
    }

    static void c2SelfCycle() {
        Node n = new Node(301);
        n.next = n;
        leakNext(n);
    }

    static void c2TwoCycle() {
        Node a = new Node(302);
        Node b = new Node(303);
        a.next = b;
        b.next = a;
        leakNext(a);
    }

    static void c2SelfCycleArray() {
        Object[] a = new Object[1];
        a[0] = a;
        globalListC2.clear();
        Collections.addAll(globalListC2, a);
    }

    static void c3DirectRun() {
        FieldSink b = new FieldSink();
        Runnable r = () -> globalPairC3 = b.p;
        b.p = new Pair(401, 402);
        r.run();
    }

    static void c3LambdaSafeHelper() {
        FieldSink b = new FieldSink();
        Runnable r = () -> globalPairC3 = b.p;
        b.p = new Pair(403, 404);
        runNow(r);
    }

    static void c3ArrayPostCapture() {
        Object[] arr = new Object[1];
        Runnable r = () -> globalPairC3 = (Pair) arr[0];
        arr[0] = new Pair(405, 406);
        runNow(r);
    }

    static void setZeroAndThrow(FieldSink[] arr, FieldSink x) {
        arr[0] = x;
        throw new RuntimeException("boom");
    }

    static void c4CalleeThrow() {
        TwoBox h = new TwoBox();
        try {
            h.setAAndThrow(globalSinkC1);
        } catch (RuntimeException ex) {
            h.b = new FieldSink();
            FieldSink alias = h.a;
            alias.p = new Pair(501, 502);
        }
    }

    static void c4ArrayThrow() {
        FieldSink[] a = new FieldSink[2];
        try {
            setZeroAndThrow(a, globalSinkC1);
        } catch (RuntimeException ex) {
            a[1] = new FieldSink();
            FieldSink alias = a[0];
            alias.p = new Pair(503, 504);
        }
    }

    static void c4LambdaThrow() {
        TwoBox h = new TwoBox();
        try {
            runNow(() -> {
                h.a = globalSinkC1;
                throw new RuntimeException("boom");
            });
        } catch (RuntimeException ex) {
            h.b = new FieldSink();
            FieldSink alias = h.a;
            alias.p = new Pair(505, 506);
        }
    }

    static void aliasingAndCycleRegressions() {
        c1aCalleeWrite();
        clobberStack(64);
        check(globalSinkC1.p != null && globalSinkC1.p.a == 101 && globalSinkC1.p.b == 202, "C1a callee write");

        c1aArrayWrite();
        clobberStack(64);
        check(globalSinkC1.p != null && globalSinkC1.p.a == 103 && globalSinkC1.p.b == 204, "C1a array write");

        c1aLambdaWrite();
        clobberStack(64);
        check(globalSinkC1.p != null && globalSinkC1.p.a == 105 && globalSinkC1.p.b == 206, "C1a lambda write");

        c1bMultiCandWrite();
        clobberStack(64);
        check(globalNestedC1.val != null && globalNestedC1.val.a == 107 && globalNestedC1.val.b == 208, "C1b multi-cand");

        c2SelfCycle();
        clobberStack(64);
        check(globalNodeC2 != null && globalNodeC2.v == 301 && globalNodeC2.next == globalNodeC2, "C2 self-cycle");

        c2TwoCycle();
        clobberStack(64);
        check(globalNodeC2 != null && globalNodeC2.v == 303 && globalNodeC2.next.v == 302 && globalNodeC2.next.next == globalNodeC2, "C2 two-cycle");

        c2SelfCycleArray();
        clobberStack(64);
        check(globalListC2.size() == 1 && globalListC2.get(0) instanceof Object[], "C2 self-cycle array");
        Object[] cycArr = (Object[]) globalListC2.get(0);
        check(cycArr[0] == cycArr, "C2 self-cycle array elem");

        c3DirectRun();
        clobberStack(64);
        check(globalPairC3 != null && globalPairC3.a == 401 && globalPairC3.b == 402, "C3 direct run");

        c3LambdaSafeHelper();
        clobberStack(64);
        check(globalPairC3 != null && globalPairC3.a == 403 && globalPairC3.b == 404, "C3 lambda_safe helper");

        c3ArrayPostCapture();
        clobberStack(64);
        check(globalPairC3 != null && globalPairC3.a == 405 && globalPairC3.b == 406, "C3 array post-capture");

        c4CalleeThrow();
        clobberStack(64);
        check(globalSinkC1.p != null && globalSinkC1.p.a == 501 && globalSinkC1.p.b == 502, "C4 callee throw");

        c4ArrayThrow();
        clobberStack(64);
        check(globalSinkC1.p != null && globalSinkC1.p.a == 503 && globalSinkC1.p.b == 504, "C4 array throw");

        c4LambdaThrow();
        clobberStack(64);
        check(globalSinkC1.p != null && globalSinkC1.p.a == 505 && globalSinkC1.p.b == 506, "C4 lambda throw");
    }

    public static void main(String[] args) {
        String[] items = new String[] { "one", "two", "three" };
        if (args.length > 0 && "--bench".equals(args[0])) {
            long s = hotPairs(200000) + hotIter(100000, items) + hotVarargs(100000)
                    + hotPrimArrays(50000) + hotLambdas(200000, "abc");
            System.out.println("FR52_BENCH " + s);
            return;
        }
        long a = hotPairs(200000);
        long b = hotIter(50000, items);
        long c = hotVarargs(50000);
        long d = hotPrimArrays(10000);
        long e = hotCustomObjArray(10000);
        long f = polymorphicTest(10000);
        long g = recurseCap(400);
        long p1b = localContainers(10000) + reqNonNullAndFinal(10000);
        gcStress();
        negativeEscapes();
        phase1bChecks();
        aliasingAndCycleRegressions();
        System.out.println("FR52_EA_OK " + a + " " + b + " " + c + " " + d + " " + e + " " + f + " " + g + " " + p1b);
    }
}
