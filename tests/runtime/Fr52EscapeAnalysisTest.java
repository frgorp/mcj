import java.lang.ref.WeakReference;
import java.util.Iterator;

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

    public static void main(String[] args) {
        String[] items = new String[] { "one", "two", "three" };
        if (args.length > 0 && "--bench".equals(args[0])) {
            long s = hotPairs(200000) + hotIter(100000, items) + hotVarargs(100000) + hotPrimArrays(50000);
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
        gcStress();
        negativeEscapes();
        System.out.println("FR52_EA_OK " + a + " " + b + " " + c + " " + d + " " + e + " " + f + " " + g);
    }
}
