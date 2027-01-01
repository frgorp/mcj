import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.TreeMap;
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
        System.out.println("AOT_HOT_LOOP_OK");
    }
}
