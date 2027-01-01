import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.Callable;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

// Regression test covering sorted GcLargeObj tracing, lazy partial-slab free-list
// reuse, 0-ref leaf classes, small-object size-class allocation helpers,
// non-moving identityHashCode stability, concurrent IdentityHashMap / Set fast paths,
// cached string literals (concat + switch), and futex-backed ExecutorService fanout.
public final class GcLargeAndLazySlabTest {
    private static void check(boolean cond, String msg) {
        if (!cond) {
            throw new AssertionError("FAIL: " + msg);
        }
    }

    // 0-ref leaf classes spanning the 32..128 B plain-object size classes.
    private static final class Leaf32 {
        int a;
        Leaf32(int a) { this.a = a; }
    }
    private static final class Leaf64 {
        long a, b, c;
        Leaf64(long v) { this.a = v; this.b = v ^ 0x5555L; this.c = v * 3L; }
    }
    private static final class Leaf128 {
        long a, b, c, d, e, f, g, h, i, j, k;
        Leaf128(long v) {
            a = v; b = v + 1; c = v + 2; d = v + 3; e = v + 4; f = v + 5;
            g = v + 6; h = v + 7; i = v + 8; j = v + 9; k = v + 10;
        }
    }
    private static final class RefNode {
        final int id;
        final RefNode next;
        final String label;
        RefNode(int id, RefNode next, String label) {
            this.id = id;
            this.next = next;
            this.label = label;
        }
    }

    private static int classifyLabel(String s) {
        switch (s) {
            case "alpha": return 1;
            case "beta": return 2;
            case "gamma": return 3;
            default: return 0;
        }
    }

    private static void testLargeObjectsAndGc() {
        final int keep = 24;
        byte[][] kept = new byte[keep][];
        int[] keptIds = new int[keep];
        for (int round = 0; round < 3; round++) {
            for (int i = 0; i < keep; i++) {
                // > 64 KiB lands in GcLargeObj.
                int sz = 70000 + ((i * 4096) & 0x7fff);
                byte[] b = new byte[sz];
                byte tag = (byte) ((round * 31 + i) & 0x7f);
                b[0] = tag;
                b[sz / 2] = (byte) (tag ^ 0x3c);
                b[sz - 1] = (byte) (tag ^ 0x5a);
                kept[i] = b;
                keptIds[i] = System.identityHashCode(b);
                // Interleave dead large objects so sorted range table shrinks and regrows.
                byte[] trash = new byte[72000 + (i & 3) * 1024];
                trash[0] = tag;
                check(trash.length >= 72000, "trash len");
            }
            System.gc();
            for (int i = 0; i < keep; i++) {
                byte[] b = kept[i];
                byte tag = (byte) ((round * 31 + i) & 0x7f);
                check(b[0] == tag, "large head corrupted at " + i);
                check(b[b.length / 2] == (byte) (tag ^ 0x3c), "large mid corrupted at " + i);
                check(b[b.length - 1] == (byte) (tag ^ 0x5a), "large tail corrupted at " + i);
                check(System.identityHashCode(b) == keptIds[i], "large identityHashCode changed");
            }
        }
        // Release all kept large objects and verify clean reclamation.
        for (int i = 0; i < keep; i++) kept[i] = null;
        System.gc();
    }

    private static void testLazyPartialSlabsAndLeafClasses() {
        final int n = 8192;
        Leaf32[] l32 = new Leaf32[n];
        Leaf64[] l64 = new Leaf64[n];
        Leaf128[] l128 = new Leaf128[n];
        RefNode[] refs = new RefNode[n];
        int[] hashes = new int[n];
        StringBuilder[] sbs = new StringBuilder[1024];
        StringBuffer[] sbufs = new StringBuffer[1024];

        for (int i = 0; i < n; i++) {
            l32[i] = new Leaf32(i);
            l64[i] = new Leaf64(i);
            l128[i] = new Leaf128(i);
            refs[i] = new RefNode(i, (i > 0 && (i & 7) != 0) ? refs[i - 1] : null, "k-" + i);
            hashes[i] = System.identityHashCode(refs[i]);
        }
        for (int i = 0; i < sbs.length; i++) {
            sbs[i] = new StringBuilder("sb_").append(i);
            sbufs[i] = new StringBuffer("buf_").append(i);
        }

        // Drop odd entries to create heavily fragmented partial slabs (free_list_dirty = 1).
        for (int i = 1; i < n; i += 2) {
            l32[i] = null;
            l64[i] = null;
            l128[i] = null;
            if ((i & 7) == 7) refs[i] = null;
        }
        for (int i = 1; i < sbs.length; i += 2) {
            sbs[i] = null;
            sbufs[i] = null;
        }
        System.gc();

        // Refill odd entries across multiple rounds to exercise lazy free-list rebuild & reuse.
        for (int round = 0; round < 4; round++) {
            for (int i = 1; i < n; i += 2) {
                l32[i] = new Leaf32(i + round * 10000);
                l64[i] = new Leaf64(i + round * 10000L);
                l128[i] = new Leaf128(i + round * 10000L);
            }
            for (int i = 1; i < n; i += 2) {
                l32[i] = null;
                l64[i] = null;
                l128[i] = null;
            }
            System.gc();
        }

        // Verify all even survivors and exact identityHashCode values stayed intact.
        for (int i = 0; i < n; i += 2) {
            check(l32[i].a == i, "Leaf32 survivor " + i);
            check(l64[i].a == i && l64[i].b == (i ^ 0x5555L) && l64[i].c == i * 3L, "Leaf64 survivor " + i);
            check(l128[i].a == i && l128[i].k == i + 10L, "Leaf128 survivor " + i);
            check(refs[i].id == i && ("k-" + i).equals(refs[i].label), "RefNode survivor " + i);
            check(System.identityHashCode(refs[i]) == hashes[i], "RefNode identityHashCode " + i);
            check(refs[i].hashCode() == hashes[i], "Object.hashCode mismatch " + i);
        }
        for (int i = 0; i < sbs.length; i += 2) {
            check(("sb_" + i).equals(sbs[i].toString()), "StringBuilder survivor " + i);
            check(("buf_" + i).equals(sbufs[i].toString()), "StringBuffer survivor " + i);
        }
        check(System.identityHashCode(null) == 0, "null identityHashCode must be 0");
    }

    private static void testIdentityHashMapAndSet() throws Exception {
        IdentityHashMap<Object, String> map = new IdentityHashMap<Object, String>();
        String k1 = new String("dup");
        String k2 = new String("dup");
        check(map.put(k1, "v1") == null, "put k1");
        check("v1".equals(map.put(k1, "v1")), "same-value put");
        check(map.put(k2, "v2") == null, "put distinct equal k2");
        check("v1".equals(map.putIfAbsent(k1, "v1-new")), "putIfAbsent existing");
        check("v1".equals(map.get(k1)), "get k1");
        check("v2".equals(map.get(k2)), "get k2");
        check(map.put(null, "null-v") == null, "put null key");
        check("null-v".equals(map.get(null)), "get null key");
        check(map.put(k2, null).equals("v2"), "put null value");
        check(map.containsKey(k2) && map.get(k2) == null, "containsKey null value");
        check(map.putIfAbsent(k2, "replaced") == null, "putIfAbsent replaces null value");
        check("replaced".equals(map.get(k2)), "after putIfAbsent null");

        // Concurrent readers + writers on synchronized IdentityHashMap & newSetFromMap.
        final Map<Object, Integer> syncMap = Collections.synchronizedMap(new IdentityHashMap<Object, Integer>());
        final Set<Object> syncSet = Collections.newSetFromMap(Collections.synchronizedMap(new IdentityHashMap<Object, Boolean>()));
        final int numKeys = 2048;
        final Object[] keys = new Object[numKeys];
        for (int i = 0; i < numKeys; i++) {
            keys[i] = new Object();
        }
        final int threads = 8;
        final CountDownLatch go = new CountDownLatch(1);
        final AtomicReference<Throwable> err = new AtomicReference<Throwable>();
        final AtomicInteger addedCount = new AtomicInteger(0);
        Thread[] ts = new Thread[threads];
        for (int t = 0; t < threads; t++) {
            final int tid = t;
            ts[t] = new Thread(new Runnable() {
                @Override
                public void run() {
                    try {
                        go.await();
                        for (int pass = 0; pass < 3; pass++) {
                            for (int i = 0; i < numKeys; i++) {
                                int idx = (i * 131 + tid * 17) & (numKeys - 1);
                                Object key = keys[idx];
                                Integer prev = syncMap.putIfAbsent(key, Integer.valueOf(idx));
                                if (prev != null && prev.intValue() != idx) {
                                    throw new AssertionError("wrong value for " + idx + ": " + prev);
                                }
                                if (syncSet.add(key)) {
                                    addedCount.incrementAndGet();
                                }
                                Integer got = syncMap.get(key);
                                if (got == null || got.intValue() != idx) {
                                    throw new AssertionError("get mismatch for " + idx);
                                }
                                if (!syncSet.contains(key)) {
                                    throw new AssertionError("set missing " + idx);
                                }
                            }
                        }
                    } catch (Throwable ex) {
                        err.compareAndSet(null, ex);
                    }
                }
            });
            ts[t].start();
        }
        go.countDown();
        for (int t = 0; t < threads; t++) ts[t].join();
        if (err.get() != null) throw new AssertionError("concurrent identity map failed", err.get());
        check(syncMap.size() == numKeys, "syncMap size " + syncMap.size());
        check(syncSet.size() == numKeys, "syncSet size " + syncSet.size());
        check(addedCount.get() == numKeys, "unique add count " + addedCount.get());
    }

    private static void testCachedLiteralsAndExactTraceCollections() {
        check(classifyLabel(new String("alpha")) == 1, "switch alpha");
        check(classifyLabel(new String("beta")) == 2, "switch beta");
        check(classifyLabel(new String("gamma")) == 3, "switch gamma");
        check(classifyLabel("other") == 0, "switch other");
        String empty = "";
        String c = "prefix-" + empty + "-suffix";
        check("prefix--suffix".equals(c), "concat " + c);

        // Exercise exact-trace collections across GC.
        Map<String, List<Integer>> hm = new HashMap<String, List<Integer>>();
        for (int i = 0; i < 512; i++) {
            List<Integer> list = new ArrayList<Integer>();
            list.add(Integer.valueOf(i));
            list.add(Integer.valueOf(i * 2));
            hm.put("item-" + i, list);
        }
        System.gc();
        for (int i = 0; i < 512; i++) {
            List<Integer> list = hm.get("item-" + i);
            check(list != null && list.size() == 2 && list.get(1).intValue() == i * 2, "hm survivor " + i);
        }
    }

    private static void testExecutorFanoutAndShutdownNow() throws Exception {
        ExecutorService pool = Executors.newFixedThreadPool(8);
        final int tasks = 2000;
        final AtomicInteger ran = new AtomicInteger(0);
        List<Future<Integer>> futs = new ArrayList<Future<Integer>>(tasks);
        for (int i = 0; i < tasks; i++) {
            final int id = i;
            if ((i & 1) == 0) {
                futs.add(pool.submit(new Callable<Integer>() {
                    @Override
                    public Integer call() {
                        ran.incrementAndGet();
                        return Integer.valueOf(id);
                    }
                }));
            } else {
                final Future<?> f = pool.submit(new Runnable() {
                    @Override
                    public void run() {
                        ran.incrementAndGet();
                    }
                });
                f.get();
            }
        }
        long sum = 0L;
        for (int i = 0; i < futs.size(); i++) {
            Integer val = futs.get(i).get();
            sum = sum + (long) val.intValue();
        }
        pool.shutdown();
        check(pool.awaitTermination(30, TimeUnit.SECONDS), "pool awaitTermination");
        check(ran.get() == tasks, "ran " + ran.get());
        long expectedSum = 0L;
        for (int i = 0; i < tasks; i += 2) {
            expectedSum = expectedSum + (long) i;
        }
        check(sum == expectedSum, "callable sum " + sum + " vs " + expectedSum);

        // Verify shutdownNow drains queued tasks and terminates promptly.
        ExecutorService single = Executors.newSingleThreadExecutor();
        final CountDownLatch started = new CountDownLatch(1);
        final CountDownLatch release = new CountDownLatch(1);
        single.submit(new Runnable() {
            @Override
            public void run() {
                started.countDown();
                try {
                    release.await(10, TimeUnit.SECONDS);
                } catch (InterruptedException ignored) {
                    Thread.currentThread().interrupt();
                }
            }
        });
        check(started.await(10, TimeUnit.SECONDS), "blocker started");
        for (int i = 0; i < 16; i++) {
            single.submit(new Runnable() {
                @Override
                public void run() {}
            });
        }
        List<Runnable> drained = single.shutdownNow();
        release.countDown();
        check(drained.size() == 16, "drained " + drained.size());
        check(single.awaitTermination(30, TimeUnit.SECONDS), "single awaitTermination");
    }

    public static void main(String[] args) throws Exception {
        testLargeObjectsAndGc();
        testLazyPartialSlabsAndLeafClasses();
        testIdentityHashMapAndSet();
        testCachedLiteralsAndExactTraceCollections();
        testExecutorFanoutAndShutdownNow();
        System.out.println("GC_LARGE_LAZY_SLAB_OK");
    }
}
