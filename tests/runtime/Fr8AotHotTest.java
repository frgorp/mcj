import java.util.AbstractMap;
import java.util.AbstractSet;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.NoSuchElementException;
import java.util.Objects;
import java.util.Set;
import java.util.function.Function;

public class Fr8AotHotTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    // --- 1. Dead getClass() and Objects.requireNonNull() ---
    private static void discardGetClass(Object o) {
        o.getClass();
    }

    private static void discardGetClassLoop(Object[] items) {
        for (int i = 0; i < items.length; i++) {
            items[i].getClass();
        }
    }

    private static Object keepRequireNonNull(Object o) {
        return Objects.requireNonNull(o);
    }

    private static void testNullChecks() {
        Object sentinel = new Object();
        discardGetClass(sentinel);
        discardGetClass(new int[2]);
        discardGetClass(new String[1]);
        check(sentinel.getClass() == Object.class, "live getClass mismatch");
        check(keepRequireNonNull(sentinel) == sentinel, "requireNonNull identity");
        Objects.requireNonNull(sentinel);

        boolean caught = false;
        try {
            discardGetClass(null);
        } catch (NullPointerException e) {
            caught = true;
        }
        check(caught, "getClass(null) must throw NPE");

        caught = false;
        try {
            Object[] arr = new Object[] { "a", "b", null, "c" };
            discardGetClassLoop(arr);
        } catch (NullPointerException e) {
            caught = true;
        }
        check(caught, "loop getClass(null) must throw NPE");

        caught = false;
        try {
            keepRequireNonNull(null);
        } catch (NullPointerException e) {
            caught = true;
            check(e.getMessage() == null, "requireNonNull NPE message should be null");
        }
        check(caught, "requireNonNull(null) must throw NPE");

        caught = false;
        try {
            Objects.requireNonNull(null);
        } catch (NullPointerException e) {
            caught = true;
            check(e.getMessage() == null, "discarded requireNonNull NPE message should be null");
        }
        check(caught, "discarded requireNonNull(null) must throw NPE");

        // Ensure getClass inside inline try/catch block unwinds cleanly.
        Object maybeNull = System.nanoTime() == 0L ? sentinel : null;
        caught = false;
        try {
            maybeNull.getClass();
        } catch (NullPointerException e) {
            caught = true;
        }
        check(caught, "inline getClass(null) must throw NPE");
    }

    // --- 2. Exact closed-world checkcast ---
    static final class LeafA {
        final int v;
        LeafA(int v) { this.v = v; }
    }
    static final class LeafB {
        final int v;
        LeafB(int v) { this.v = v; }
    }
    static class Base {
        final int tag;
        Base(int tag) { this.tag = tag; }
    }
    static class Sub1 extends Base {
        Sub1(int tag) { super(tag); }
    }
    static class Sub2 extends Base {
        Sub2(int tag) { super(tag); }
    }

    private static LeafA castLeafA(Object o) { return (LeafA) o; }
    private static Base castBase(Object o) { return (Base) o; }
    private static String castString(Object o) { return (String) o; }
    private static int[] castIntArr(Object o) { return (int[]) o; }
    private static String[] castStrArr(Object o) { return (String[]) o; }
    private static Object[] castObjArr(Object o) { return (Object[]) o; }
    private static LeafA[] castLeafAArr(Object o) { return (LeafA[]) o; }
    private static Base[] castBaseArr(Object o) { return (Base[]) o; }

    private static void expectCce(Runnable r, String label) {
        try {
            r.run();
        } catch (ClassCastException e) {
            check(e.getMessage() != null && !e.getMessage().isEmpty(), label + " missing msg");
            return;
        }
        throw new AssertionError(label + " did not throw CCE");
    }

    private static void testExactCasts() {
        LeafA a = new LeafA(7);
        LeafB b = new LeafB(9);
        Sub1 s1 = new Sub1(1);
        Sub2 s2 = new Sub2(2);
        check(castLeafA(a).v == 7, "castLeafA ok");
        check(castLeafA(null) == null, "castLeafA null");
        expectCce(() -> castLeafA(b), "castLeafA(b)");
        expectCce(() -> castLeafA("x"), "castLeafA(String)");

        check(castBase(s1).tag == 1 && castBase(s2).tag == 2, "castBase ok");
        check(castBase(null) == null, "castBase null");
        expectCce(() -> castBase(a), "castBase(LeafA)");

        check("hi".equals(castString("hi")) && castString(null) == null, "castString ok");
        expectCce(() -> castString(Integer.valueOf(1)), "castString(Integer)");

        int[] ia = new int[] { 3 };
        String[] sa = new String[] { "k" };
        int[][] ia2 = new int[][] { ia };
        LeafA[] la = new LeafA[] { a };
        Sub1[] s1a = new Sub1[] { s1 };
        check(castIntArr(ia)[0] == 3 && castIntArr(null) == null, "castIntArr ok");
        expectCce(() -> castIntArr(new long[1]), "castIntArr(long[])");
        expectCce(() -> castIntArr("x"), "castIntArr(String)");

        check(castStrArr(sa)[0].equals("k") && castStrArr(null) == null, "castStrArr ok");
        expectCce(() -> castStrArr(new Object[1]), "castStrArr(Object[])");

        check(castObjArr(sa) == sa && castObjArr(ia2) == ia2 && castObjArr(null) == null, "castObjArr ok");
        expectCce(() -> castObjArr(ia), "castObjArr(int[])");
        expectCce(() -> castObjArr(a), "castObjArr(LeafA)");

        check(castLeafAArr(la) == la && castLeafAArr(null) == null, "castLeafAArr ok");
        expectCce(() -> castLeafAArr(new LeafB[1]), "castLeafAArr(LeafB[])");
        expectCce(() -> castLeafAArr(new Object[1]), "castLeafAArr(Object[])");

        // Covariant non-exact array cast must still succeed.
        check(castBaseArr(s1a) == s1a, "castBaseArr(Sub1[]) covariant ok");
        expectCce(() -> castBaseArr(la), "castBaseArr(LeafA[])");

        // Loop with inline exact checkcast + discarded getClass.
        Object[] mixed = new Object[] { new LeafA(1), new LeafA(2), new LeafA(3) };
        int sum = 0;
        for (int i = 0; i < mixed.length; i++) {
            LeafA elem = (LeafA) mixed[i];
            elem.getClass();
            sum += elem.v;
        }
        check(sum == 6, "loop cast sum");
    }

    // --- 3. Guarded recursion & vdisp dispatch (preserve_most slow path) ---
    private static int recurSum(int n, int a, int b, int c, int d) {
        if (n <= 0) return a + b + c + d;
        return recurSum(n - 1, a + 1, b, c, d) + 1;
    }

    private static int infiniteRecur(int n) {
        if (n == -999999999) return 0;
        return infiniteRecur(n + 1) + 1;
    }

    private static void testStackChecks() throws Exception {
        List<Function<Integer, Integer>> fns = List.of(
            x -> x + 1,
            x -> x * 2,
            x -> x - 3,
            x -> x ^ 5
        );
        int acc = 10;
        for (int i = 0; i < 1000; i++) {
            acc = fns.get(i & 3).apply(acc);
        }
        check(acc != 0, "vdisp apply result");

        // Fresh thread hits mcj_stack_check_slow_pm on first guarded call; verify args survive.
        final int[] res = new int[1];
        Thread t = new Thread(() -> {
            int r = recurSum(64, 10, 20, 30, 40);
            int fv = fns.get(1).apply(21);
            res[0] = r + fv;
        });
        t.start();
        t.join();
        check(res[0] == (64 + 100 + 64) + 42, "fresh thread stack check args preserved: " + res[0]);

        // Unbounded recursion triggers StackOverflowError on a fresh thread.
        final boolean[] soe = new boolean[1];
        Thread t2 = new Thread(() -> {
            try {
                infiniteRecur(0);
            } catch (StackOverflowError e) {
                soe[0] = true;
            }
        });
        t2.start();
        t2.join();
        check(soe[0], "infinite recursion must throw StackOverflowError");
    }

    // --- 4. McjObj::j_hashCode and j_equals fast path ---
    static class PlainMid {}
    static class PlainDeep extends PlainMid {}
    static class PlainDeep2 extends PlainDeep {}
    static class OverrideObj extends PlainMid {
        final int id;
        OverrideObj(int id) { this.id = id; }
        @Override public int hashCode() { return id * 31 + 7; }
        @Override public boolean equals(Object o) {
            return (o instanceof OverrideObj) && ((OverrideObj) o).id == id;
        }
    }
    static class SingletonSet extends AbstractSet<String> {
        final String v;
        SingletonSet(String v) { this.v = v; }
        @Override public int size() { return 1; }
        @Override public Iterator<String> iterator() {
            return new Iterator<String>() {
                boolean done;
                @Override public boolean hasNext() { return !done; }
                @Override public String next() {
                    if (done) throw new NoSuchElementException();
                    done = true;
                    return v;
                }
            };
        }
    }
    static class SingletonMap extends AbstractMap<String, Integer> {
        final String k;
        final Integer v;
        SingletonMap(String k, Integer v) { this.k = k; this.v = v; }
        @Override public Set<Map.Entry<String, Integer>> entrySet() {
            Set<Map.Entry<String, Integer>> s = new HashSet<>();
            s.add(new AbstractMap.SimpleImmutableEntry<>(k, v));
            return s;
        }
    }

    private static void verifyObjHashEquals() {
        PlainDeep p1 = new PlainDeep();
        PlainDeep p2 = new PlainDeep();
        PlainDeep2 p3 = new PlainDeep2();
        check(p1.hashCode() == System.identityHashCode(p1), "plain deep identity hash");
        check(p3.hashCode() == System.identityHashCode(p3), "plain deep2 identity hash");
        check(p1.equals(p1) && !p1.equals(p2), "plain deep identity equals");

        Map<Object, Integer> hm = new HashMap<>();
        hm.put(p1, 1);
        hm.put(p2, 2);
        hm.put(p3, 3);
        hm.put(new OverrideObj(5), 50);
        hm.put(new SingletonSet("alpha"), 100);
        hm.put(new SingletonMap("beta", 7), 200);

        check(Integer.valueOf(1).equals(hm.get(p1)), "hm get p1");
        check(Integer.valueOf(2).equals(hm.get(p2)), "hm get p2");
        check(Integer.valueOf(3).equals(hm.get(p3)), "hm get p3");
        check(Integer.valueOf(50).equals(hm.get(new OverrideObj(5))), "hm get override");
        check(Integer.valueOf(100).equals(hm.get(new SingletonSet("alpha"))), "hm get AbstractSet");
        check(Integer.valueOf(200).equals(hm.get(new SingletonMap("beta", 7))), "hm get AbstractMap");

        // Repeat lookups to exercise warm TLS cache path.
        for (int i = 0; i < 128; i++) {
            check(Integer.valueOf(1).equals(hm.get(p1)), "warm p1");
            check(Integer.valueOf(3).equals(hm.get(p3)), "warm p3");
            check(Integer.valueOf(100).equals(hm.get(new SingletonSet("alpha"))), "warm set");
            check(Integer.valueOf(200).equals(hm.get(new SingletonMap("beta", 7))), "warm map");
        }
    }

    private static void testObjHashEquals() throws Exception {
        verifyObjHashEquals();
        Thread[] ts = new Thread[4];
        final Throwable[] err = new Throwable[1];
        for (int i = 0; i < ts.length; i++) {
            ts[i] = new Thread(() -> {
                try {
                    verifyObjHashEquals();
                } catch (Throwable t) {
                    err[0] = t;
                }
            });
            ts[i].start();
        }
        for (Thread t : ts) t.join();
        if (err[0] != null) throw new AssertionError("worker hash/equals failed", err[0]);
    }

    public static void main(String[] args) throws Exception {
        testNullChecks();
        testExactCasts();
        testStackChecks();
        testObjHashEquals();
        System.out.println("FR8_AOT_HOT_OK");
    }
}
