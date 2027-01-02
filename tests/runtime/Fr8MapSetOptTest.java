import java.util.AbstractMap;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.NoSuchElementException;
import java.util.Properties;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicInteger;

// Regression tests for IdentityHashMap locking/seqlock snapshots, flat table growth,
// and trivial-payload allocation fast paths.
public final class Fr8MapSetOptTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static final class ReentrantToString {
        final IdentityHashMap<Object, Object> map;
        final Object existingKey;
        int seenSize = -1;
        ReentrantToString(IdentityHashMap<Object, Object> map, Object existingKey) {
            this.map = map;
            this.existingKey = existingKey;
        }
        @Override
        public String toString() {
            // Exercises recursive IdentLock acquisition on the same thread without
            // structural modification (updating an existing key preserves modCount).
            seenSize = map.size();
            map.put(existingKey, "updated-in-toString");
            return "reent";
        }
    }

    private static final class CustomEntryMap extends AbstractMap<String, Integer> {
        private final Set<Entry<String, Integer>> entries =
                Collections.singleton(new SimpleImmutableEntry<String, Integer>("k", 42));
        @Override
        public Set<Entry<String, Integer>> entrySet() {
            return entries;
        }
    }

    public static void main(String[] args) throws Exception {
        // 1. IdentityHashMap empty / cleared / null key / null value / tombstone lookup
        IdentityHashMap<Object, Object> ihm = new IdentityHashMap<Object, Object>();
        Object def = new Object();
        Object k1 = new String("dup");
        Object k2 = new String("dup");
        check(ihm.get(k1) == null, "empty get");
        check(ihm.getOrDefault(k1, def) == def, "empty getOrDefault");
        check(!ihm.containsKey(k1), "empty containsKey");
        check(!ihm.keySet().iterator().hasNext(), "empty keySet iter");
        check(!ihm.values().iterator().hasNext(), "empty values iter");
        check(!ihm.entrySet().iterator().hasNext(), "empty entrySet iter");

        ihm.put(k1, "v1");
        ihm.put(k2, null);
        ihm.put(null, "vnull");
        check("v1".equals(ihm.get(k1)), "k1 hit");
        check(ihm.get(k2) == null, "k2 null val");
        check(ihm.containsKey(k2), "k2 null val containsKey");
        check(ihm.getOrDefault(k2, def) == null, "k2 null val getOrDefault must not return def");
        check("vnull".equals(ihm.get(null)), "null key hit");
        check(ihm.getOrDefault(null, def).equals("vnull"), "null key getOrDefault");
        check(ihm.remove(k1).equals("v1"), "remove k1");
        check(ihm.get(k1) == null && !ihm.containsKey(k1), "post-tombstone miss");
        check(ihm.getOrDefault(k1, def) == def, "post-tombstone getOrDefault");
        ihm.clear();
        check(ihm.isEmpty(), "cleared empty");
        check(ihm.get(k2) == null && ihm.getOrDefault(null, def) == def, "cleared lookups");
        check(!ihm.keySet().iterator().hasNext() && !ihm.values().iterator().hasNext(), "cleared empty iter");

        // 2. Collections.newSetFromMap empty / non-empty / cleared / add / null
        boolean threw = false;
        try { Collections.newSetFromMap(null); } catch (NullPointerException e) { threw = true; }
        check(threw, "newSetFromMap(null) NPE");
        IdentityHashMap<Object, Boolean> backing = new IdentityHashMap<Object, Boolean>();
        backing.put(k1, Boolean.TRUE);
        threw = false;
        try { Collections.newSetFromMap(backing); } catch (IllegalArgumentException e) { threw = true; }
        check(threw, "newSetFromMap(non-empty) IAE");
        backing.clear();
        Set<Object> idSet = Collections.newSetFromMap(backing);
        check(!idSet.iterator().hasNext(), "cleared newSetFromMap iter empty");
        check(idSet.add(k1), "add k1");
        check(!idSet.add(k1), "add k1 dup");
        check(idSet.add(k2), "add k2 distinct ref");
        check(idSet.add(null), "add null");
        check(!idSet.add(null), "add null dup");
        check(idSet.contains(k1) && idSet.contains(k2) && idSet.contains(null), "contains all 3");
        check(idSet.size() == 3, "size 3");

        // Unmodifiable set iterator rejects remove()
        Set<Object> unmodIdSet = Collections.unmodifiableSet(idSet);
        Iterator<Object> uit = unmodIdSet.iterator();
        check(uit.hasNext(), "unmod hasNext");
        uit.next();
        threw = false;
        try { uit.remove(); } catch (UnsupportedOperationException e) { threw = true; }
        check(threw, "unmod idSet iter remove UOE");

        // 3. IdentityHashMap iterators spanning cap <= 64 (lock-free snapshot) and cap > 64 (locked)
        int[] sizes = new int[] { 0, 1, 2, 5, 6, 7, 16, 48, 49, 100 };
        for (int n : sizes) {
            IdentityHashMap<Object, String> m = new IdentityHashMap<Object, String>();
            List<Object> ks = new ArrayList<Object>(n);
            for (int i = 0; i < n; i++) {
                Object k = new Object();
                ks.add(k);
                m.put(k, (i % 3 == 0) ? "shared" : ("v" + i));
            }
            int kc = 0;
            for (Iterator<Object> it = m.keySet().iterator(); it.hasNext(); ) {
                check(m.containsKey(it.next()), "keySet elem present n=" + n);
                kc++;
            }
            check(kc == n, "keySet count n=" + n);

            int vc = 0;
            int removed = 0;
            for (Iterator<String> it = m.values().iterator(); it.hasNext(); ) {
                String v = it.next();
                vc++;
                if ("shared".equals(v)) {
                    it.remove();
                    removed++;
                }
            }
            check(vc == n, "values count n=" + n);
            int expectedRemoved = (n == 0) ? 0 : ((n - 1) / 3 + 1);
            check(removed == expectedRemoved, "values remove dup count n=" + n);
            check(m.size() == n - expectedRemoved, "remaining size after values remove n=" + n);
            for (int i = 0; i < n; i++) {
                if (i % 3 == 0) check(!m.containsKey(ks.get(i)), "shared key removed");
                else check(("v" + i).equals(m.get(ks.get(i))), "non-shared key kept");
            }
        }

        // 4. Recursive IdentLock via toString() + replaceAll()
        IdentityHashMap<Object, Object> rmap = new IdentityHashMap<Object, Object>();
        Object rk = new Object();
        ReentrantToString rts = new ReentrantToString(rmap, rk);
        rmap.put(rk, "init");
        rmap.put(rts, "x");
        String rs = rmap.toString();
        check(rs.contains("reent") && rts.seenSize == 2, "reentrant toString ok");
        check("updated-in-toString".equals(rmap.get(rk)), "reentrant put applied");
        rmap.replaceAll((Object k, Object v) -> String.valueOf(v) + "!");
        check("updated-in-toString!".equals(rmap.get(rk)), "replaceAll updated");

        // 5. Properties defaults (verifies union with IdentLock)
        Properties baseProps = new Properties();
        baseProps.setProperty("a", "1");
        Properties childProps = new Properties(baseProps);
        childProps.setProperty("b", "2");
        System.gc();
        check("1".equals(childProps.getProperty("a")), "Properties defaults preserved");
        check("2".equals(childProps.getProperty("b")), "Properties own key preserved");

        // 6. CHM.keySet().add throws UOE; CHM identity hit & empty shard miss
        ConcurrentHashMap<Object, Object> chm = new ConcurrentHashMap<Object, Object>();
        check(chm.get(k1) == null, "CHM empty get");
        threw = false;
        try { chm.keySet().add(k1); } catch (UnsupportedOperationException e) { threw = true; }
        check(threw, "CHM.keySet().add UOE");
        for (int i = 0; i < 64; i++) {
            Object k = new Object();
            chm.put(k, "val" + i);
            check(("val" + i).equals(chm.get(k)), "CHM ident hit");
        }

        // 7. Custom Map subclass & unmodifiable IdentityHashMap entrySet dispatch
        CustomEntryMap cm = new CustomEntryMap();
        check(cm.size() == 1 && Integer.valueOf(42).equals(cm.get("k")), "custom Map entrySet");
        Map<Object, Object> unmodIhm = Collections.unmodifiableMap(new IdentityHashMap<Object, Object>(
                Collections.singletonMap(k1, "u")));
        Iterator<Map.Entry<Object, Object>> eit = unmodIhm.entrySet().iterator();
        check(eit.hasNext() && "u".equals(eit.next().getValue()), "unmod IHM entrySet value");

        // 8. Empty iterators & grow/rehash for HashMap/LinkedHashMap/TreeMap/HashSet/LinkedHashSet/TreeSet
        HashMap<Integer, Integer> hm = new HashMap<Integer, Integer>();
        Iterator<Integer> hmit = hm.values().iterator();
        check(!hmit.hasNext(), "empty HashMap values iter");
        threw = false;
        try { hmit.next(); } catch (NoSuchElementException e) { threw = true; }
        check(threw, "empty HashMap values iter next NSEE");
        for (int i = 0; i < 300; i++) hm.put(Integer.valueOf(i), Integer.valueOf(i * 3));
        check(hm.size() == 300 && Integer.valueOf(897).equals(hm.get(Integer.valueOf(299))), "HashMap grow 300");

        LinkedHashMap<Integer, Integer> lhm = new LinkedHashMap<Integer, Integer>();
        check(!lhm.keySet().iterator().hasNext(), "empty LHM iter");
        for (int i = 0; i < 200; i++) lhm.put(Integer.valueOf(i), Integer.valueOf(i));
        int prev = -1;
        for (Integer v : lhm.values()) {
            check(v.intValue() == prev + 1, "LHM order");
            prev = v.intValue();
        }
        check(prev == 199, "LHM count");

        check(!new HashSet<Object>().iterator().hasNext(), "empty HashSet iter");
        check(!new LinkedHashSet<Object>().iterator().hasNext(), "empty LinkedHashSet iter");
        check(!new TreeMap<Integer, Integer>().values().iterator().hasNext(), "empty TreeMap iter");
        check(!new TreeSet<Integer>().iterator().hasNext(), "empty TreeSet iter");

        // 9. Multi-thread IdentityHashMap set add deduplication + concurrent reads
        //    (AOT runtime guards IdentityHashMap with IdentLock; OpenJDK's is unsynchronized)
        if ("mcj-aot".equals(System.getProperty("java.vm.name"))) {
            final int numKeys = 128;
            final Object[] shared = new Object[numKeys];
            for (int i = 0; i < numKeys; i++) shared[i] = new Object();
            final Set<Object> concSet = Collections.newSetFromMap(new IdentityHashMap<Object, Boolean>());
            final AtomicInteger added = new AtomicInteger(0);
            Thread[] threads = new Thread[4];
            for (int t = 0; t < 4; t++) {
                final int tid = t;
                threads[t] = new Thread(new Runnable() {
                    @Override
                    public void run() {
                        int loc = 0;
                        for (int i = 0; i < numKeys; i++) {
                            Object o = shared[(i * 17 + tid * 31) % numKeys];
                            if (concSet.add(o)) loc++;
                            concSet.contains(o);
                        }
                        added.addAndGet(loc);
                    }
                });
                threads[t].start();
            }
            for (Thread th : threads) th.join();
            check(added.get() == numKeys && concSet.size() == numKeys, "4T concurrent IHM add dedup");
        }

        System.out.println("FR8_MAP_SET_OPT_OK");
    }
}
