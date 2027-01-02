import java.util.ArrayList;
import java.util.Collections;
import java.util.EnumSet;
import java.util.HashMap;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

public class Fr8MapHotTest {
    enum Color { RED, GREEN, BLUE }

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static void expectNpe(Runnable r, String msg) {
        try {
            r.run();
        } catch (NullPointerException expected) {
            return;
        }
        throw new AssertionError("FAIL (expected NPE): " + msg);
    }

    private static void testEmptyAndFastPaths() {
        final IdentityHashMap<Object, String> idm = new IdentityHashMap<Object, String>();
        check(idm.get("x") == null, "empty idm.get");
        check("def".equals(idm.getOrDefault("x", "def")), "empty idm.getOrDefault");
        check(!idm.containsKey("x"), "empty idm.containsKey");
        check(!idm.keySet().contains("x"), "empty idm.keySet.contains");
        Object k1 = new Object();
        idm.put(k1, "v1");
        check("v1".equals(idm.get(k1)), "idm.get hit");
        check(idm.get(new Object()) == null, "idm.get miss");
        check("v1".equals(idm.getOrDefault(k1, "def")), "idm.getOrDefault hit");
        check("def".equals(idm.getOrDefault(new Object(), "def")), "idm.getOrDefault miss");
        idm.put(k1, null);
        check(idm.containsKey(k1), "idm.containsKey null val");
        check(idm.getOrDefault(k1, "def") == null, "idm.getOrDefault null val");

        final Set<Object> idSet = Collections.newSetFromMap(new IdentityHashMap<Object, Boolean>());
        check(!idSet.contains(k1), "empty idSet.contains");
        check(idSet.add(k1) && !idSet.add(k1), "idSet.add");
        check(idSet.contains(k1) && !idSet.contains(new Object()), "idSet.contains");

        final ConcurrentHashMap<String, Integer> chm = new ConcurrentHashMap<String, Integer>();
        check(chm.get("a") == null, "empty chm.get");
        check(Integer.valueOf(7).equals(chm.getOrDefault("a", 7)), "empty chm.getOrDefault");
        check(!chm.containsKey("a"), "empty chm.containsKey");
        check(!chm.keySet().contains("a"), "empty chm.keySet.contains");
        expectNpe(new Runnable() { public void run() { chm.get(null); } }, "empty chm.get(null)");
        expectNpe(new Runnable() { public void run() { chm.getOrDefault(null, 1); } }, "empty chm.getOrDefault(null)");
        expectNpe(new Runnable() { public void run() { chm.containsKey(null); } }, "empty chm.containsKey(null)");
        expectNpe(new Runnable() { public void run() { chm.keySet().contains(null); } }, "empty chm.keySet.contains(null)");

        final Set<String> chmSet = ConcurrentHashMap.newKeySet();
        check(!chmSet.contains("a"), "empty chmSet.contains");
        expectNpe(new Runnable() { public void run() { chmSet.contains(null); } }, "empty chmSet.contains(null)");
        check(chmSet.add("a") && chmSet.contains("a") && !chmSet.add("a"), "chmSet add/contains");

        HashSet<String> hs = new HashSet<String>();
        LinkedHashSet<String> lhs = new LinkedHashSet<String>();
        EnumSet<Color> es = EnumSet.noneOf(Color.class);
        ArrayList<String> al = new ArrayList<String>();
        check(!hs.contains("a") && !lhs.contains("a") && !es.contains(Color.RED) && !al.contains("a"), "empty sets/list");
        hs.add("a"); lhs.add("a"); es.add(Color.GREEN); al.add("a");
        check(hs.contains("a") && lhs.contains("a") && es.contains(Color.GREEN) && !es.contains(Color.RED), "non-empty sets");
        check(al.contains("a") && !al.contains("b"), "non-empty list");

        String orig = new String(new char[] { 's', 'i', 'n', 'g' });
        String copy = new String(new char[] { 's', 'i', 'n', 'g' });
        List<String> sl = Collections.singletonList(orig);
        check(sl.contains(orig) && sl.contains(copy) && !sl.contains("no") && !sl.contains(null), "singleton contains");
        List<String> nsl = Collections.singletonList(null);
        check(nsl.contains(null) && !nsl.contains("no"), "null singleton contains");

        // Large flat_rehash (exercises prefetch path for old_cap >= 64)
        HashMap<Integer, Integer> big = new HashMap<Integer, Integer>();
        for (int i = 0; i < 600; i++) big.put(i, i * 3);
        for (int i = 0; i < 300; i += 2) big.remove(i);
        for (int i = 600; i < 1200; i++) big.put(i, i * 3);
        check(big.size() == 1050, "big rehash size: " + big.size());
        check(Integer.valueOf(303).equals(big.get(101)), "big rehash odd");
        check(big.get(100) == null, "big rehash removed");
        check(Integer.valueOf(3597).equals(big.get(1199)), "big rehash new");
        check(big.keySet().contains(1199) && !big.keySet().contains(100), "big keySet.contains");
    }

    private static void testEightThreadContention() throws Exception {
        final int nThreads = 8;
        final int perThread = 1500;
        final int sharedKeys = 500;
        final ConcurrentHashMap<String, Integer> chm = new ConcurrentHashMap<String, Integer>();
        final Set<String> chmSet = ConcurrentHashMap.newKeySet();
        final Set<Object> syncIdSet = Collections.synchronizedSet(
                Collections.newSetFromMap(new IdentityHashMap<Object, Boolean>()));
        final Map<Object, Integer> syncIdMap = Collections.synchronizedMap(
                new IdentityHashMap<Object, Integer>());
        final Object[] sharedObjs = new Object[sharedKeys];
        for (int i = 0; i < sharedKeys; i++) sharedObjs[i] = new Object();
        final Object[][] privObjs = new Object[nThreads][perThread];
        for (int t = 0; t < nThreads; t++) {
            for (int i = 0; i < perThread; i++) privObjs[t][i] = new Object();
        }
        final AtomicInteger sharedWinners = new AtomicInteger(0);
        final AtomicInteger setWinners = new AtomicInteger(0);
        final AtomicInteger idSetWinners = new AtomicInteger(0);
        final AtomicReference<Throwable> err = new AtomicReference<Throwable>();
        final CountDownLatch start = new CountDownLatch(1);
        Thread[] threads = new Thread[nThreads];
        for (int t = 0; t < nThreads; t++) {
            final int tid = t;
            threads[t] = new Thread(new Runnable() {
                public void run() {
                    try {
                        start.await();
                        for (int i = 0; i < sharedKeys; i++) {
                            String sk = "sh_" + i;
                            if (chm.putIfAbsent(sk, tid) == null) sharedWinners.incrementAndGet();
                            Integer v = chm.get(sk);
                            check(v != null, "chm shared get null");
                            if (chmSet.add(sk)) setWinners.incrementAndGet();
                            check(chmSet.contains(sk), "chmSet shared contains");
                            if (syncIdSet.add(sharedObjs[i])) idSetWinners.incrementAndGet();
                            check(syncIdSet.contains(sharedObjs[i]), "syncIdSet shared contains");
                        }
                        for (int i = 0; i < perThread; i++) {
                            String pk = "t" + tid + "_" + i;
                            check(chm.putIfAbsent(pk, i) == null, "chm priv putIfAbsent dup");
                            check(Integer.valueOf(i).equals(chm.get(pk)), "chm priv get");
                            check(chmSet.add(pk) && chmSet.contains(pk), "chmSet priv");
                            Object po = privObjs[tid][i];
                            check(syncIdSet.add(po) && syncIdSet.contains(po), "syncIdSet priv");
                            syncIdMap.put(po, i);
                            check(Integer.valueOf(i).equals(syncIdMap.getOrDefault(po, -1)), "syncIdMap getOrDefault");
                            if ((i & 63) == 0) {
                                byte[] churn = new byte[2048];
                                if (churn[0] != 0) throw new AssertionError("non-zero");
                            }
                        }
                    } catch (Throwable ex) {
                        err.compareAndSet(null, ex);
                    }
                }
            });
            threads[t].start();
        }
        start.countDown();
        for (int t = 0; t < nThreads; t++) threads[t].join();
        if (err.get() != null) throw new AssertionError("contention failure", err.get());
        check(sharedWinners.get() == sharedKeys, "sharedWinners=" + sharedWinners.get());
        check(setWinners.get() == sharedKeys, "setWinners=" + setWinners.get());
        check(idSetWinners.get() == sharedKeys, "idSetWinners=" + idSetWinners.get());
        int expectedTotal = sharedKeys + nThreads * perThread;
        check(chm.size() == expectedTotal, "chm.size=" + chm.size());
        check(chmSet.size() == expectedTotal, "chmSet.size=" + chmSet.size());
        check(syncIdSet.size() == expectedTotal, "syncIdSet.size=" + syncIdSet.size());
        check(syncIdMap.size() == nThreads * perThread, "syncIdMap.size=" + syncIdMap.size());
    }

    public static void main(String[] args) throws Exception {
        testEmptyAndFastPaths();
        testEightThreadContention();
        System.out.println("FR8_MAP_HOT_OK");
    }
}
