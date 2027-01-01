import java.util.AbstractList;
import java.util.AbstractMap;
import java.util.AbstractSequentialList;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.ConcurrentModificationException;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.LinkedList;
import java.util.List;
import java.util.ListIterator;
import java.util.Map;
import java.util.Set;
import java.util.Vector;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.Function;

// Regression tests for flat/sharded/identity map fast paths and List.get.
public final class MapFastPathTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static final class CollidingKey {
        final int id;
        final int bucket;
        CollidingKey(int id, int bucket) { this.id = id; this.bucket = bucket; }
        @Override public int hashCode() { return bucket; }
        @Override public boolean equals(Object o) {
            return (o instanceof CollidingKey) && ((CollidingKey) o).id == this.id;
        }
    }

    private static final class ReentrantKey {
        final int id;
        final Map<Object, String> target;
        final boolean[] trigger;
        ReentrantKey(int id, Map<Object, String> target, boolean[] trigger) {
            this.id = id; this.target = target; this.trigger = trigger;
        }
        @Override public int hashCode() { return 0x12345; }
        @Override public boolean equals(Object o) {
            if (trigger[0]) {
                trigger[0] = false;
                for (int i = 0; i < 64; i++) target.put("reent-" + i, "v" + i);
            }
            return (o instanceof ReentrantKey) && ((ReentrantKey) o).id == this.id;
        }
    }

    private static final class EvictingLhm extends LinkedHashMap<String, Integer> {
        final int cap;
        int evicted;
        EvictingLhm(int cap) { super(4, 0.75f, false); this.cap = cap; }
        @Override protected boolean removeEldestEntry(Map.Entry<String, Integer> eldest) {
            if (size() > cap) { evicted++; return true; }
            return false;
        }
    }

    private static final class TinyAbstractMap extends AbstractMap<String, String> {
        private final HashMap<String, String> inner = new HashMap<String, String>();
        @Override public Set<Entry<String, String>> entrySet() { return inner.entrySet(); }
        @Override public String put(String k, String v) { return inner.put(k, v); }
    }

    private static final class CustomList extends AbstractList<String> {
        @Override public String get(int index) {
            if (index < 0 || index >= 3) throw new IndexOutOfBoundsException("bad:" + index);
            return "c" + index;
        }
        @Override public int size() { return 3; }
    }

    private static final class CustomSeqList extends AbstractSequentialList<String> {
        private final List<String> data = Arrays.asList("s0", "s1", "s2");
        @Override public ListIterator<String> listIterator(int index) { return data.listIterator(index); }
        @Override public int size() { return data.size(); }
    }

    private static void testFlatMap(Map<Object, String> m, String label, boolean checkOrder) {
        check(m.isEmpty() && m.size() == 0, label + " empty");
        check(m.get("missing") == null && !m.containsKey("missing"), label + " miss empty");
        check("def".equals(m.getOrDefault("missing", "def")), label + " default empty");
        check(m.get(null) == null && !m.containsKey(null), label + " null miss empty");

        // Null key + null value vs absent.
        check(m.put(null, "nv0") == null, label + " put null");
        check("nv0".equals(m.get(null)) && m.containsKey(null), label + " get null");
        check("nv0".equals(m.putIfAbsent(null, "nv1")), label + " putIfAbsent null hit");
        check("nv0".equals(m.put(null, null)), label + " put null->null");
        check(m.get(null) == null && m.containsKey(null), label + " contains null->null");
        check(m.getOrDefault(null, "def") == null, label + " getOrDefault null->null");
        check(m.putIfAbsent(null, "nv2") == null, label + " putIfAbsent null->null replaces");
        check("nv2".equals(m.get(null)), label + " get null after replace");
        check("nv2".equals(m.remove(null)) && !m.containsKey(null), label + " remove null");
        check(m.putIfAbsent(null, "nv3") == null && "nv3".equals(m.get(null)), label + " reinsert null");

        // Distinct String instances and hash collisions ("Aa" and "BB" share hash 2112).
        String aa1 = new String(new char[]{'A', 'a'});
        String aa2 = new String(new char[]{'A', 'a'});
        String bb1 = new String(new char[]{'B', 'B'});
        String bb2 = new String(new char[]{'B', 'B'});
        check(aa1 != aa2 && aa1.hashCode() == bb1.hashCode(), label + " string setup");
        check(m.put(aa1, "va") == null, label + " put Aa");
        check("va".equals(m.get(aa2)) && m.containsKey(aa2), label + " get Aa copy");
        check(m.get(bb1) == null && !m.containsKey(bb1), label + " miss BB");
        check(m.putIfAbsent(aa2, "va2").equals("va"), label + " putIfAbsent Aa copy");
        check(m.putIfAbsent(bb1, "vb") == null && "vb".equals(m.get(bb2)), label + " putIfAbsent BB");
        check("va".equals(m.put(aa2, "va3")) && "va3".equals(m.get(aa1)), label + " overwrite Aa");
        check(m.put("nullval", null) == null && m.containsKey("nullval"), label + " nullval");
        check(m.getOrDefault("nullval", "d") == null, label + " nullval getOrDefault");
        check(m.putIfAbsent("nullval", "nv") == null && "nv".equals(m.get("nullval")), label + " nullval putIfAbsent");

        // Grow through many rehashes and tombstones.
        for (int i = 0; i < 600; i++) {
            String k = "k-" + i;
            check(m.put(k, "v-" + i) == null, label + " put " + i);
        }
        for (int i = 0; i < 600; i += 2) {
            check(("v-" + i).equals(m.remove("k-" + i)), label + " rm " + i);
        }
        check("nv3".equals(m.get(null)), label + " null survived rehash");
        for (int i = 0; i < 600; i++) {
            String k = "k-" + i;
            if ((i & 1) == 0) check(m.get(k) == null && !m.containsKey(k), label + " removed " + i);
            else check(("v-" + i).equals(m.get(k)) && m.containsKey(k), label + " kept " + i);
        }

        // Colliding custom keys + re-entrant equals triggering rehash.
        for (int i = 0; i < 40; i++) {
            m.put(new CollidingKey(i, 77), "ck-" + i);
        }
        for (int i = 0; i < 40; i++) {
            check(("ck-" + i).equals(m.get(new CollidingKey(i, 77))), label + " ck " + i);
        }
        boolean[] trig = new boolean[]{false};
        ReentrantKey rk1 = new ReentrantKey(1, m, trig);
        ReentrantKey rk2 = new ReentrantKey(2, m, trig);
        m.put(rk1, "r1");
        trig[0] = true;
        check(m.get(rk2) == null, label + " reentrant get miss");
        trig[0] = true;
        check("r1".equals(m.put(new ReentrantKey(1, m, trig), "r1b")), label + " reentrant put update");
        check("r1b".equals(m.get(rk1)), label + " reentrant get after update");
        check("v63".equals(m.get("reent-63")), label + " reentrant side inserts");

        if (checkOrder) {
            Iterator<Object> it = m.keySet().iterator();
            check(it.next() == null, label + " order first null");
            check(aa1.equals(it.next()), label + " order second Aa");
        }
    }

    private static void testLinkedAccessOrderAndEvict() {
        LinkedHashMap<String, Integer> lru = new LinkedHashMap<String, Integer>(4, 0.75f, true);
        lru.put("a", 1);
        lru.put("b", 2);
        lru.put("c", 3);
        check(lru.containsKey("a"), "lru containsKey");
        check(lru.keySet().iterator().next().equals("a"), "lru containsKey keeps order");
        check(lru.get("a") == 1, "lru get a");
        check(lru.getOrDefault("b", -1) == 2, "lru getOrDefault b");
        check(lru.getOrDefault("z", -1) == -1, "lru getOrDefault miss");
        List<String> order = new ArrayList<String>(lru.keySet());
        check(order.equals(Arrays.asList("c", "a", "b")), "lru order=" + order);

        lru.put(null, 0);
        check(lru.get(null) == 0, "lru null get");
        order = new ArrayList<String>(lru.keySet());
        check(order.get(order.size() - 1) == null, "lru null at tail");

        EvictingLhm ev = new EvictingLhm(2);
        ev.put("x", 1);
        ev.put("y", 2);
        ev.put("z", 3);
        ev.put("y", 20); // update must not evict
        check(ev.size() == 2 && ev.evicted == 1 && !ev.containsKey("x") && ev.get("y") == 20, "evict lhm");
    }

    private static void testConcurrentHashMap() throws Exception {
        final ConcurrentHashMap<Object, String> chm = new ConcurrentHashMap<Object, String>();
        check(chm.isEmpty() && chm.size() == 0, "chm empty");
        check(chm.get("x") == null && !chm.containsKey("x"), "chm miss empty");

        // Null checks.
        int npes = 0;
        try { chm.get(null); } catch (NullPointerException e) { npes++; }
        try { chm.containsKey(null); } catch (NullPointerException e) { npes++; }
        try { chm.getOrDefault(null, "d"); } catch (NullPointerException e) { npes++; }
        try { chm.put(null, "v"); } catch (NullPointerException e) { npes++; }
        try { chm.put("k", null); } catch (NullPointerException e) { npes++; }
        try { chm.putIfAbsent(null, "v"); } catch (NullPointerException e) { npes++; }
        try { chm.putIfAbsent("k", null); } catch (NullPointerException e) { npes++; }
        try { chm.computeIfAbsent(null, new Function<Object, String>() {
            @Override public String apply(Object k) { return "v"; }
        }); } catch (NullPointerException e) { npes++; }
        check(npes == 8, "chm npes=" + npes);

        // Distinct equal strings, collisions, same-value put, putIfAbsent, computeIfAbsent.
        String aa1 = new String(new char[]{'A', 'a'});
        String aa2 = new String(new char[]{'A', 'a'});
        String val = "shared";
        check(chm.putIfAbsent(aa1, val) == null, "chm pia miss");
        check(chm.size() == 1 && !chm.isEmpty(), "chm size 1");
        check(chm.putIfAbsent(aa2, "other") == val, "chm pia lockfree hit");
        check(chm.put(aa2, val) == val, "chm put same ref");
        check(chm.put(aa2, "v2").equals(val) && "v2".equals(chm.get(aa1)), "chm put update");
        check(chm.put("BB", "vb") == null && "vb".equals(chm.get(new String(new char[]{'B', 'B'}))), "chm BB");
        check(chm.size() == 2, "chm size 2");

        final AtomicInteger calls = new AtomicInteger();
        String r1 = chm.computeIfAbsent("BB", new Function<Object, String>() {
            @Override public String apply(Object k) { calls.incrementAndGet(); return "x"; }
        });
        check("vb".equals(r1) && calls.get() == 0, "chm cia hit");
        String r2 = chm.computeIfAbsent("CC", new Function<Object, String>() {
            @Override public String apply(Object k) { calls.incrementAndGet(); return null; }
        });
        check(r2 == null && calls.get() == 1 && !chm.containsKey("CC"), "chm cia null");
        String r3 = chm.computeIfAbsent("CC", new Function<Object, String>() {
            @Override public String apply(Object k) { calls.incrementAndGet(); return "vc"; }
        });
        check("vc".equals(r3) && calls.get() == 2 && chm.size() == 3, "chm cia insert");
        check(chm.remove("CC", "wrong") == false && chm.size() == 3, "chm rm_eq miss");
        check(chm.remove("CC", "vc") == true && chm.size() == 2, "chm rm_eq hit");
        check("vb".equals(chm.remove("BB")) && chm.size() == 1, "chm rm");
        chm.clear();
        check(chm.isEmpty() && chm.size() == 0 && chm.get(aa1) == null, "chm clear");

        // Colliding custom keys under shard lock (rehashes across all 16 shards).
        for (int i = 0; i < 64; i++) {
            chm.put(new CollidingKey(i, i & 3), "ck-" + i);
        }
        check(chm.size() == 64, "chm colliding size=" + chm.size());
        for (int i = 0; i < 64; i++) {
            check(("ck-" + i).equals(chm.get(new CollidingKey(i, i & 3))), "chm ck get " + i);
        }

        // newKeySet and newSetFromMap.
        Set<String> ks = ConcurrentHashMap.newKeySet();
        check(ks.add("a") && !ks.add(new String(new char[]{'a'})) && ks.size() == 1, "chm newKeySet");
        Set<String> sfm = Collections.newSetFromMap(new ConcurrentHashMap<String, Boolean>());
        check(sfm.add("b") && !sfm.add(new String(new char[]{'b'})) && sfm.size() == 1, "chm newSetFromMap");

        // Unmodifiable wrapper.
        Map<String, String> unmod = Collections.unmodifiableMap(new ConcurrentHashMap<String, String>());
        int uoes = 0;
        try { unmod.put("a", "1"); } catch (UnsupportedOperationException e) { uoes++; }
        try { unmod.putIfAbsent("a", "1"); } catch (UnsupportedOperationException e) { uoes++; }
        check(uoes == 2, "chm unmod uoes=" + uoes);

        // Multi-threaded stress across all 16 shards.
        final ConcurrentHashMap<String, Integer> mt = new ConcurrentHashMap<String, Integer>();
        final Set<String> mtSet = ConcurrentHashMap.newKeySet();
        final int nThreads = 6;
        final int perThread = 500;
        final AtomicReference<Throwable> err = new AtomicReference<Throwable>();
        Thread[] ts = new Thread[nThreads];
        for (int t = 0; t < nThreads; t++) {
            final int tid = t;
            ts[t] = new Thread(new Runnable() {
                @Override public void run() {
                    try {
                        for (int i = 0; i < perThread; i++) {
                            String shared = "s-" + (i & 63);
                            mt.putIfAbsent(shared, Integer.valueOf(i & 63));
                            mtSet.add(shared);
                            Integer got = mt.get(shared);
                            if (got == null || got.intValue() != (i & 63)) {
                                throw new AssertionError("bad shared " + shared + "=" + got);
                            }
                            String own = "t" + tid + "-" + i;
                            mt.put(own, Integer.valueOf(i));
                            if ((i & 3) == 0) {
                                mt.computeIfAbsent("c-" + ((i >> 2) & 31), new Function<String, Integer>() {
                                    @Override public Integer apply(String k) { return Integer.valueOf(99); }
                                });
                            }
                            if ((i & 7) == 0) {
                                int sz = mt.size();
                                if (sz <= 0 || mt.isEmpty()) throw new AssertionError("bad sz=" + sz);
                            }
                        }
                    } catch (Throwable ex) {
                        err.compareAndSet(null, ex);
                    }
                }
            });
            ts[t].start();
        }
        for (Thread t : ts) t.join();
        if (err.get() != null) throw new AssertionError("mt chm failed", err.get());
        int expected = 64 + 32 + nThreads * perThread;
        check(mt.size() == expected && mtSet.size() == 64, "mt chm size=" + mt.size() + " set=" + mtSet.size());
    }

    private static void testIdentityAndAbstractMap() {
        IdentityHashMap<String, Integer> ihm = new IdentityHashMap<String, Integer>();
        check(ihm.isEmpty() && ihm.get(null) == null, "ihm empty");
        ihm.put(null, 0);
        check(ihm.get(null) == 0 && ihm.containsKey(null), "ihm null");
        String[] keys = new String[500];
        for (int i = 0; i < keys.length; i++) {
            keys[i] = new String(new char[]{'a'});
            check(ihm.put(keys[i], i) == null, "ihm put " + i);
        }
        check(ihm.size() == 501, "ihm size");
        for (int i = 0; i < keys.length; i++) {
            check(ihm.get(keys[i]) == i, "ihm get " + i);
        }
        check(ihm.putIfAbsent(keys[10], 999) == 10 && ihm.get(keys[10]) == 10, "ihm pia hit");
        check(ihm.remove(keys[10]) == 10 && ihm.get(keys[10]) == null, "ihm rm");
        check(ihm.putIfAbsent(keys[10], 777) == null && ihm.get(keys[10]) == 777, "ihm pia miss");

        TinyAbstractMap am = new TinyAbstractMap();
        check(am.put("k", "v") == null && "v".equals(am.get("k")) && am.containsKey("k"), "abstract map");
        check("v".equals(am.putIfAbsent("k", "v2")) && am.putIfAbsent("k2", "v2") == null, "abstract map pia");
        check("d".equals(am.getOrDefault("nope", "d")), "abstract map default");
    }

    private static void testListGet() {
        ArrayList<String> al = new ArrayList<String>(Arrays.asList("a", "b", "c"));
        check("a".equals(al.get(0)) && "c".equals(al.get(2)), "al get");
        int oob = 0;
        try { al.get(-1); } catch (IndexOutOfBoundsException e) { oob++; }
        try { al.get(3); } catch (IndexOutOfBoundsException e) { oob++; }
        check(oob == 2, "al oob");

        List<String> ll = new LinkedList<String>(al);
        List<String> vec = new Vector<String>(al);
        List<String> sync = Collections.synchronizedList(new ArrayList<String>(al));
        List<String> unmod = Collections.unmodifiableList(al);
        check("b".equals(ll.get(1)) && "b".equals(vec.get(1)) && "b".equals(sync.get(1)) && "b".equals(unmod.get(1)),
              "list variants");

        List<String> sub = al.subList(1, 3);
        check("b".equals(sub.get(0)) && "c".equals(sub.get(1)), "sublist get");
        boolean cme = false;
        al.add("d");
        try { sub.get(0); } catch (ConcurrentModificationException e) { cme = true; }
        check(cme, "sublist cme");

        CustomList cl = new CustomList();
        check("c0".equals(cl.get(0)) && "c2".equals(cl.get(2)), "custom list");
        CustomSeqList csl = new CustomSeqList();
        check("s1".equals(csl.get(1)), "custom seq list");
        oob = 0;
        try { cl.get(3); } catch (IndexOutOfBoundsException e) { oob++; }
        try { csl.get(3); } catch (IndexOutOfBoundsException e) { oob++; }
        check(oob == 2, "custom list oob");

        List<String> nl = null;
        boolean npe = false;
        try { nl.get(0); } catch (NullPointerException e) { npe = true; }
        check(npe, "null list npe");
    }

    public static void main(String[] args) throws Exception {
        testFlatMap(new HashMap<Object, String>(), "HashMap", false);
        testFlatMap(new LinkedHashMap<Object, String>(), "LinkedHashMap", true);
        testLinkedAccessOrderAndEvict();
        testConcurrentHashMap();
        testIdentityAndAbstractMap();
        testListGet();
        System.gc();
        System.out.println("MAP_FAST_PATH_OK");
    }
}
