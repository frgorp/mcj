import java.util.AbstractMap;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.EnumMap;
import java.util.EnumSet;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Hashtable;
import java.util.IdentityHashMap;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.LinkedList;
import java.util.List;
import java.util.Map;
import java.util.PriorityQueue;
import java.util.Properties;
import java.util.Set;
import java.util.Stack;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.Vector;
import java.util.WeakHashMap;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.Consumer;
import java.util.function.IntUnaryOperator;

public class AotHotLoopTest {
    static volatile long sink;
    static final List<String> INIT_LOG = new ArrayList<>();

    static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    // 1. 3-cycle mutual tail recursion (would collapse to a loop under -O3
    // if only a single DFS back-edge carried `notail`).
    static long cycA(long n) {
        if (n == -1L) return 0L;
        return cycB(n + 1L);
    }

    static long cycB(long n) {
        if (n == -2L) return 0L;
        return cycC(n + 1L);
    }

    static long cycC(long n) {
        if (n == -3L) return 0L;
        return cycA(n + 1L);
    }

    // 2. Speculative guard_cid cycle: single user implementation of Runnable
    // (builtin interface also implemented by runtime classes), where the
    // speculative fast path bypasses vdisp__run.
    static final class SpecRec implements Runnable {
        Runnable target;
        public void run() {
            sink += 1L;
            target.run();
        }
    }

    // 3. Method-reference / lambda cycle through vdisp -> lam_sam -> vdisp.
    interface Hop {
        int go(int x);
    }

    static final class HopImpl implements Hop {
        IntUnaryOperator op;
        public int go(int x) {
            if (x == -1) return 0;
            return op.applyAsInt(x + 1);
        }
    }

    // 3b. Split-vdisp tail-recursive cycles (flat_vtable: 4 user Iterator impls;
    // switch: 2 user ArrayList.size impls), keeping vdisp inlineable/unguarded.
    static final class CyclicIter implements Iterator<Object> {
        Iterator<Object> next;
        @Override public boolean hasNext() { return stepHasNext(next); }
        @Override public Object next() { return next.next(); }
    }
    static boolean stepHasNext(Iterator<Object> it) { return it.hasNext(); }
    static final class LeafIterA implements Iterator<Object> {
        @Override public boolean hasNext() { return false; }
        @Override public Object next() { return "a"; }
    }
    static final class LeafIterB implements Iterator<Object> {
        @Override public boolean hasNext() { return true; }
        @Override public Object next() { return "b"; }
    }
    static final class LeafIterC implements Iterator<Object> {
        @Override public boolean hasNext() { return false; }
        @Override public Object next() { return "c"; }
    }
    static final class CyclicList extends ArrayList<Object> {
        List<Object> peer;
        @Override public int size() { return peer.size(); }
    }
    static final class LeafList extends ArrayList<Object> {
        @Override public int size() { return 1; }
    }

    // 3d. Split-vdisp hashCode/equals tail recursion (with multiple user impls).
    static final class CyclicEq {
        Object peer;
        @Override public int hashCode() { return peer.hashCode(); }
        @Override public boolean equals(Object o) { return peer.equals(o); }
    }
    static final class LeafEqA {
        @Override public int hashCode() { return 17; }
        @Override public boolean equals(Object o) { return o instanceof LeafEqA; }
    }
    static final class LeafEqB {
        @Override public int hashCode() { return 31; }
        @Override public boolean equals(Object o) { return o instanceof LeafEqB; }
    }
    static int directCyclicHash(CyclicEq c) { return c.hashCode(); }

    static void runSoeSuite(String tag) {
        boolean caught = false;
        try {
            sink = cycA(0L);
        } catch (StackOverflowError e) {
            caught = true;
        }
        check(caught, tag + "/cyc3 did not throw SOE");

        SpecRec sr = new SpecRec();
        sr.target = sr;
        caught = false;
        try {
            Runnable r = sr;
            r.run();
        } catch (StackOverflowError e) {
            caught = true;
        }
        check(caught, tag + "/spec-guard did not throw SOE");

        HopImpl h = new HopImpl();
        h.op = h::go;
        caught = false;
        try {
            sink = h.go(0);
        } catch (StackOverflowError e) {
            caught = true;
        }
        check(caught, tag + "/lambda-v2v did not throw SOE");

        // 3b. Split-vdisp flat_vtable & switch-arm SOE + non-recursive leaves.
        @SuppressWarnings("unchecked")
        Iterator<Object>[] leaves = new Iterator[] { new LeafIterA(), new LeafIterB(), new LeafIterC() };
        check(!leaves[0].hasNext() && leaves[1].hasNext() && !leaves[2].hasNext(), tag + "/leaf-iter-hasNext");
        check("a".equals(leaves[0].next()) && "b".equals(leaves[1].next()) && "c".equals(leaves[2].next()),
                tag + "/leaf-iter-next");
        CyclicIter ci = new CyclicIter();
        ci.next = ci;
        caught = false;
        try {
            if (ci.hasNext()) sink += 1L;
        } catch (StackOverflowError e) {
            caught = true;
        }
        check(caught, tag + "/split-vdisp-hasNext did not throw SOE");
        caught = false;
        try {
            if (ci.next() != null) sink += 1L;
        } catch (StackOverflowError e) {
            caught = true;
        }
        check(caught, tag + "/split-vdisp-next did not throw SOE");

        List<Object> ll = new LeafList();
        check(ll.size() == 1, tag + "/leaf-list-size");
        CyclicList cl = new CyclicList();
        cl.peer = cl;
        caught = false;
        try {
            sink = ((List<Object>) cl).size();
        } catch (StackOverflowError e) {
            caught = true;
        }
        check(caught, tag + "/split-vdisp-size did not throw SOE");

        // 3c. Split-vdisp with lambda SAM target (Iterable.iterator()).
        @SuppressWarnings("unchecked")
        Iterable<Object>[] itBox = new Iterable[2];
        itBox[0] = () -> itBox[0].iterator();
        itBox[1] = () -> Collections.emptyIterator();
        check(!itBox[1].iterator().hasNext(), tag + "/split-vdisp-iter-leaf");
        caught = false;
        try {
            if (itBox[0].iterator().hasNext()) sink += 1L;
        } catch (StackOverflowError e) {
            caught = true;
        }
        check(caught, tag + "/split-vdisp-iter-lambda did not throw SOE");

        // 3d. Split-vdisp hashCode/equals SOE + leaf checks.
        Object la = new LeafEqA(), lb = new LeafEqB();
        check(la.hashCode() == 17 && lb.hashCode() == 31, tag + "/leaf-hash");
        check(la.equals(new LeafEqA()) && !la.equals(lb), tag + "/leaf-eq");
        CyclicEq ceDirect = new CyclicEq();
        ceDirect.peer = la;
        check(directCyclicHash(ceDirect) == 17, tag + "/direct-cyclic-hash");
        CyclicEq ce = new CyclicEq();
        ce.peer = ce;
        Object ceo = ce;
        caught = false;
        try {
            sink = ceo.hashCode();
        } catch (StackOverflowError e) {
            caught = true;
        }
        check(caught, tag + "/split-vdisp-hashCode did not throw SOE");
        caught = false;
        try {
            if (ceo.equals(la)) sink += 1L;
        } catch (StackOverflowError e) {
            caught = true;
        }
        check(caught, tag + "/split-vdisp-equals did not throw SOE");

        // 4. Builtin callback recursion without any user List.forEach override
        // (exercises synthetic extra_cb signature node).
        List<Object> list = new ArrayList<>();
        list.add("x");
        caught = false;
        try {
            Consumer<Object> rec = new Consumer<>() {
                @Override
                public void accept(Object o) {
                    list.forEach(this);
                }
            };
            list.forEach(rec);
        } catch (StackOverflowError e) {
            caught = true;
        }
        check(caught, tag + "/extra-cb did not throw SOE");
    }

    // 5. clinit_covered_by correctness.
    interface IfaceWithClinit {
        int MARK = recordInit("IfaceWithClinit");
        default int ifaceVal() { return MARK; }
    }

    static int recordInit(String name) {
        INIT_LOG.add(name);
        return INIT_LOG.size();
    }

    static class Base {
        static final int BASE_VAL = recordInit("Base");
        static Base makePlainSub() { return new PlainSub(); }
        static Base makeOwnClinitSub() { return new OwnClinitSub(); }
        static Base makeIfaceSub() { return new IfaceSub(); }
        int val() { return BASE_VAL; }
    }

    static final class PlainSub extends Base {
    }

    static final class OwnClinitSub extends Base {
        static final int SUB_VAL = recordInit("OwnClinitSub");
        @Override int val() { return SUB_VAL; }
    }

    static final class IfaceSub extends Base implements IfaceWithClinit {
        @Override int val() { return ifaceVal(); }
    }

    static void testClinitOrder() {
        Base p = Base.makePlainSub();
        check(p.val() == 1, "Base init order wrong: " + INIT_LOG);
        check(INIT_LOG.size() == 1, "PlainSub should not add init: " + INIT_LOG);

        Base o = Base.makeOwnClinitSub();
        check(o.val() == 2, "OwnClinitSub clinit skipped: " + INIT_LOG);
        check(INIT_LOG.contains("OwnClinitSub"), "missing OwnClinitSub: " + INIT_LOG);

        Base i = Base.makeIfaceSub();
        check(i.val() == 3, "IfaceWithClinit clinit skipped: " + INIT_LOG);
        check(INIT_LOG.contains("IfaceWithClinit"), "missing IfaceWithClinit: " + INIT_LOG);
    }

    // 6. 16-slot mixed-CID vdisp builtin cache dispatch correctness across
    // multiple Map implementations (and one user subclass to force vdisp__get).
    static final class TinyMap extends HashMap<String, Integer> {
        @Override public Integer get(Object key) { return super.get(key); }
    }

    static void testMapVdispCache() {
        String k = new String("key");
        Map<String, Integer> m1 = new HashMap<>(); m1.put(k, 1);
        Map<String, Integer> m2 = new LinkedHashMap<>(); m2.put(k, 2);
        Map<String, Integer> m3 = new TreeMap<>(); m3.put(k, 3);
        Map<String, Integer> m4 = new IdentityHashMap<>(); m4.put(k, 4);
        Map<String, Integer> m5 = new ConcurrentHashMap<>(); m5.put(k, 5);
        Map<String, Integer> m6 = Collections.unmodifiableMap(m1);
        Map<String, Integer> m7 = new TinyMap(); m7.put(k, 7);
        @SuppressWarnings("unchecked")
        Map<String, Integer>[] maps = new Map[] { m1, m2, m3, m4, m5, m6, m7 };
        int[] expected = { 1, 2, 3, 4, 5, 1, 7 };
        for (int iter = 0; iter < 50; ++iter) {
            for (int i = 0; i < maps.length; ++i) {
                Integer v = maps[i].get(k);
                check(v != null && v.intValue() == expected[i],
                        "map[" + i + "] returned " + v + " expected " + expected[i]);
            }
        }
    }

    // 7. $assertionsDisabled branch-weight hint must preserve exact semantics.
    static void checkAssert(boolean ok) {
        assert ok : "assert-failed";
    }

    // 8. Static byte[] vs boolean[] baload/bastore specialization + mixed fallback.
    static final class ByteHolder {
        final byte[] data;
        final boolean[] flags;
        ByteHolder(byte[] d, boolean[] f) { this.data = d; this.flags = f; }
    }

    static int readByteParam(byte[] a, int i) { return a[i]; }
    static boolean readBoolParam(boolean[] a, int i) { return a[i]; }
    static void writeByteAndBool(byte[] b, boolean[] z, int v) {
        b[0] = (byte) v;
        z[0] = (v & 1) != 0;
    }
    static int compareBytes(ByteHolder a, ByteHolder b) {
        int n = Math.min(a.data.length, b.data.length);
        for (int i = 0; i < n; ++i) {
            int d = (a.data[i] & 0xFF) - (b.data[i] & 0xFF);
            if (d != 0) return d;
        }
        return a.data.length - b.data.length;
    }
    static int readByteAcrossTryCatch(boolean useNull, byte[] fallback) {
        byte[] a = null;
        try {
            if (!useNull) a = new byte[] { (byte) 0xFE, 127 };
            if (useNull) throw new RuntimeException();
        } catch (RuntimeException e) {
            a = fallback;
        }
        return a[0] + a[1];
    }
    static int readAfterCast(Object o, boolean isBool) {
        if (isBool) return ((boolean[]) o)[0] ? 1 : 0;
        return ((byte[]) o)[0];
    }
    static void testPrimArrays() {
        byte[] b = new byte[] { -1, (byte) 0x80, 0, 127 };
        boolean[] z = new boolean[] { true, false, true };
        check(readByteParam(b, 0) == -1 && readByteParam(b, 1) == -128 && readByteParam(b, 3) == 127,
                "byte[] sign-extension");
        check(readBoolParam(z, 0) && !readBoolParam(z, 1), "boolean[] load");
        writeByteAndBool(b, z, -3);
        check(b[0] == -3 && z[0], "bastore byte/bool -3");
        writeByteAndBool(b, z, -2);
        check(b[0] == -2 && !z[0], "bastore byte/bool -2");
        ByteHolder h1 = new ByteHolder(new byte[] { 1, (byte) 0x80, 0 }, z);
        ByteHolder h2 = new ByteHolder(new byte[] { 1, 0x7F, 0 }, z);
        check(compareBytes(h1, h2) > 0 && compareBytes(h2, h1) < 0 && compareBytes(h1, h1) == 0,
                "compareBytes unsigned");
        check(readByteAcrossTryCatch(false, new byte[] { 1, 2 }) == 125, "byte[] try");
        check(readByteAcrossTryCatch(true, new byte[] { -10, 3 }) == -7, "byte[] catch");
        check(readAfterCast(new byte[] { -1 }, false) == -1, "cast byte[]");
        check(readAfterCast(new boolean[] { true }, true) == 1, "cast boolean[]");
        // Empty array OOB (elems.ptr load before bounds branch must not fault).
        boolean oob = false;
        try { sink = readByteParam(new byte[0], 0); } catch (ArrayIndexOutOfBoundsException e) { oob = true; }
        check(oob, "empty byte[] OOB");
    }

    // 9. Builtin-interface CID-bitset checkcast/instanceof fast paths + negative/subclass/null.
    enum TinyEnum { A, B }
    static final class TinySet extends HashSet<String> {}
    static Object hide(Object o) { return (sink == -999999L) ? null : o; }
    static void expectCCE(Runnable r, String msg) {
        try { r.run(); } catch (ClassCastException e) { return; }
        throw new AssertionError("expected CCE: " + msg);
    }
    static void testBuiltinIfaceCasts() {
        Object[] sets = {
            new HashSet<>(), new LinkedHashSet<>(), new TreeSet<>(),
            EnumSet.of(TinyEnum.A), Collections.newSetFromMap(new IdentityHashMap<>()),
            ConcurrentHashMap.newKeySet(), new TinySet(),
            Collections.unmodifiableSet(new HashSet<>()), Collections.synchronizedSet(new HashSet<>()),
        };
        for (Object s : sets) {
            Object h = hide(s);
            check(h instanceof Set && h instanceof Collection && !(h instanceof List) && !(h instanceof Map),
                    "set instanceof: " + s.getClass());
            check(((Set<?>) h) == s && ((Collection<?>) h) == s, "set checkcast: " + s.getClass());
        }
        Object[] lists = {
            new ArrayList<>(), new LinkedList<>(), new Vector<>(), new Stack<>(),
            Arrays.asList("a"), Collections.unmodifiableList(new ArrayList<>()),
            Collections.synchronizedList(new ArrayList<>()),
        };
        for (Object l : lists) {
            Object h = hide(l);
            check(h instanceof List && h instanceof Collection && !(h instanceof Set) && !(h instanceof Map),
                    "list instanceof: " + l.getClass());
            check(((List<?>) h) == l && ((Collection<?>) h) == l, "list checkcast: " + l.getClass());
        }
        Object[] queues = { new ArrayDeque<>(), new PriorityQueue<>() };
        for (Object q : queues) {
            Object h = hide(q);
            check(h instanceof Collection && !(h instanceof List) && !(h instanceof Set),
                    "queue instanceof: " + q.getClass());
            check(((Collection<?>) h) == q, "queue checkcast: " + q.getClass());
        }
        Object[] maps = {
            new HashMap<>(), new LinkedHashMap<>(), new TreeMap<>(), new Hashtable<>(),
            new Properties(), new IdentityHashMap<>(), new WeakHashMap<>(),
            new ConcurrentHashMap<>(), new EnumMap<>(TinyEnum.class), new TinyMap(),
        };
        for (Object m : maps) {
            Object h = hide(m);
            check(h instanceof Map && !(h instanceof Collection) && !(h instanceof Set),
                    "map instanceof: " + m.getClass());
            check(((Map<?, ?>) h) == m, "map checkcast: " + m.getClass());
        }
        Map<String, String> sm = new HashMap<>();
        sm.put("k", "v");
        Object[] entries = {
            sm.entrySet().iterator().next(),
            new AbstractMap.SimpleEntry<>("k", "v"),
            new AbstractMap.SimpleImmutableEntry<>("k", "v"),
        };
        for (Object e : entries) {
            Object h = hide(e);
            check(h instanceof Map.Entry && !(h instanceof Map), "entry instanceof: " + e.getClass());
            check(((Map.Entry<?, ?>) h) == e, "entry checkcast: " + e.getClass());
        }
        Object nil = hide(null);
        check(!(nil instanceof Set) && !(nil instanceof List) && !(nil instanceof Map) && !(nil instanceof Map.Entry),
                "null instanceof");
        check(((Set<?>) nil) == null && ((List<?>) nil) == null && ((Map<?, ?>) nil) == null, "null checkcast");
        expectCCE(() -> { Set<?> x = (Set<?>) hide(new ArrayList<>()); sink = x.size(); }, "List->Set");
        expectCCE(() -> { Collection<?> x = (Collection<?>) hide(new HashMap<>()); sink = x.size(); }, "Map->Col");
        expectCCE(() -> { Map.Entry<?, ?> x = (Map.Entry<?, ?>) hide("s"); sink = x.hashCode(); }, "Str->Entry");
    }

    // 10. 1-D object-array checkcast/instanceof fast paths (incl. covariance & primitive arrays).
    static void testArrayCasts() {
        Object oa = hide(new Object[1]);
        Object sa = hide(new String[1]);
        Object ia = hide(new int[1]);
        Object iaa = hide(new int[1][1]);
        Object ba = hide(new Base[1]);
        Object psa = hide(new PlainSub[1]);
        Object nil = hide(null);
        check(oa instanceof Object[] && sa instanceof Object[] && iaa instanceof Object[] && ba instanceof Object[],
                "ref arrays instanceof Object[]");
        check(!(ia instanceof Object[]) && !(hide("x") instanceof Object[]) && !(nil instanceof Object[]),
                "non-ref-arrays instanceof Object[]");
        check(((Object[]) sa).length == 1 && ((Object[]) iaa).length == 1 && ((Object[]) nil) == null,
                "checkcast Object[]");
        check(sa instanceof String[] && !(oa instanceof String[]) && !(ia instanceof String[]),
                "instanceof String[]");
        check(((String[]) sa).length == 1 && ((String[]) nil) == null, "checkcast String[]");
        check(psa instanceof Base[] && ba instanceof Base[] && !(oa instanceof Base[]) && !(ba instanceof PlainSub[]),
                "covariant user array instanceof");
        check(((Base[]) psa).length == 1 && ((PlainSub[]) psa).length == 1, "covariant user array checkcast");
        expectCCE(() -> { Object[] x = (Object[]) ia; sink = x.length; }, "int[]->Object[]");
        expectCCE(() -> { String[] x = (String[]) oa; sink = x.length; }, "Object[]->String[]");
        expectCCE(() -> { PlainSub[] x = (PlainSub[]) ba; sink = x.length; }, "Base[]->PlainSub[]");
    }

    public static void main(String[] args) throws Exception {
        if (args.length > 0 && "--expect-assert".equals(args[0])) {
            boolean threw = false;
            try {
                checkAssert(false);
            } catch (AssertionError e) {
                threw = true;
            }
            check(threw, "AssertionError did not fire when assertions enabled");
            System.out.println("AOT_HOT_LOOP_ASSERT_OK");
            return;
        }
        checkAssert(false);
        runSoeSuite("main");
        AtomicReference<Throwable> err = new AtomicReference<>();
        Thread worker = new Thread(() -> {
            try {
                runSoeSuite("worker");
            } catch (Throwable t) {
                err.set(t);
            }
        });
        worker.start();
        worker.join(10000);
        check(!worker.isAlive(), "worker hung");
        if (err.get() != null) throw new AssertionError("worker failed", err.get());
        testClinitOrder();
        testMapVdispCache();
        testPrimArrays();
        testBuiltinIfaceCasts();
        testArrayCasts();
        System.out.println("AOT_HOT_LOOP_OK");
    }
}
