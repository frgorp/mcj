import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.ConcurrentModificationException;
import java.util.EnumSet;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.NoSuchElementException;
import java.util.SequencedSet;
import java.util.Set;
import java.util.concurrent.CopyOnWriteArraySet;

// Regression tests for flat GC-managed open-addressing LinkedHashMap / LinkedHashSet
// (insertion order, accessOrder LRU, removeEldestEntry, tombstones/rehash, null key/val,
// forward & reversed sequencedKeySet iterators + remove + CME, subclassing, EnumSet.copyOf,
// and tight STW GC tracing).
public final class LinkedHashMapFlatTest {
    private enum Color { RED, GREEN, BLUE, YELLOW }

    private static final class CollidingKey {
        final int id;
        final int bucket;
        CollidingKey(int id, int bucket) {
            this.id = id;
            this.bucket = bucket;
        }
        @Override public int hashCode() { return bucket; }
        @Override public boolean equals(Object o) {
            return (o instanceof CollidingKey) && ((CollidingKey) o).id == this.id;
        }
        @Override public String toString() { return "K" + id; }
    }

    private static class LruMap<K, V> extends LinkedHashMap<K, V> {
        final int maxSize;
        int evicted;
        K lastEvictedKey;
        final String tag;
        LruMap(int maxSize, String tag) {
            super(4, 0.75f, true);
            this.maxSize = maxSize;
            this.tag = tag;
        }
        LruMap(Map<K, V> src, int maxSize, String tag) {
            super(src);
            this.maxSize = maxSize;
            this.tag = tag;
        }
        @Override
        protected boolean removeEldestEntry(Map.Entry<K, V> eldest) {
            // Dereference final subclass field so calling removeEldestEntry before
            // subclass field initialization (clone / copy-ctor) fails immediately.
            check(tag != null && tag.length() >= 0, "tag initialized");
            if (size() > maxSize) {
                evicted++;
                lastEvictedKey = eldest.getKey();
                return true;
            }
            return false;
        }
    }

    private static final class PlainSubMap extends LinkedHashMap<String, String> {
        long extra = 123456789L;
        String note;
        PlainSubMap(String note) { this.note = note; }
    }

    private static final class LruMapCloneOverride<K, V> extends LruMap<K, V> {
        LruMapCloneOverride(int maxSize, String tag) { super(maxSize, tag); }
        @Override
        public Object clone() { return super.clone(); }
    }

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static <T> List<T> toList(Iterator<T> it) {
        List<T> out = new ArrayList<>();
        while (it.hasNext()) out.add(it.next());
        return out;
    }

    private static <K, V> List<K> keys(LinkedHashMap<K, V> m) {
        return toList(m.keySet().iterator());
    }

    private static void testBasicAndNulls() {
        LinkedHashMap<String, Integer> m = new LinkedHashMap<>();
        check(m.isEmpty() && m.size() == 0, "empty");
        check(m.get("x") == null && !m.containsKey("x"), "miss");
        check(m.getOrDefault("x", 99) == 99, "getOrDefault miss");
        check(m.remove("x") == null, "remove miss");
        check(keys(m).isEmpty(), "empty keys");

        m.put("b", 2);
        m.put(null, 0);
        m.put("a", null);
        m.put("c", 3);
        check(m.size() == 4, "size 4");
        check(m.containsKey(null) && m.get(null) == 0, "null key");
        check(m.containsKey("a") && m.get("a") == null, "null val");
        check(m.getOrDefault("a", 77) == null, "getOrDefault null val");
        check(keys(m).equals(Arrays.asList("b", null, "a", "c")), "order: " + keys(m));
        check(toList(m.values().iterator()).equals(Arrays.asList(2, 0, null, 3)), "values");

        // Updating existing key in insertion-order mode keeps position and does not trigger CME.
        Iterator<String> it = m.keySet().iterator();
        check("b".equals(it.next()), "iter b");
        check(m.put("a", 10) == null, "put existing null");
        check(it.next() == null, "iter null after put existing");
        check("a".equals(it.next()), "iter a");
        check("c".equals(it.next()), "iter c");
        check(!it.hasNext(), "iter end");

        // Re-inserting removed key appends at tail.
        check(m.remove(null) == 0, "remove null");
        check(m.remove(null) == null, "remove null again");
        m.put(null, -1);
        check(keys(m).equals(Arrays.asList("b", "a", "c", null)), "reinsert tail");

        // entry.setValue updates in place.
        for (Map.Entry<String, Integer> e : m.entrySet()) {
            if ("c".equals(e.getKey())) {
                check(e.setValue(30) == 3, "setValue");
            }
        }
        check(m.get("c") == 30, "after setValue");

        // clear and reuse
        m.clear();
        check(m.isEmpty() && m.size() == 0 && keys(m).isEmpty(), "cleared");
        check(m.get("a") == null && !m.containsKey("a"), "cleared get");
        m.put("z", 9);
        check(keys(m).equals(Arrays.asList("z")), "reuse after clear");
    }

    private static void testAccessOrderAndLru() {
        LinkedHashMap<String, Integer> m = new LinkedHashMap<>(4, 0.75f, true);
        m.put("a", 1);
        m.put("b", null);
        m.put(null, 3);
        m.put("d", 4);
        check(keys(m).equals(Arrays.asList("a", "b", null, "d")), "init");

        // get moves to tail
        check(m.get("a") == 1, "get a");
        check(keys(m).equals(Arrays.asList("b", null, "d", "a")), "after get a");

        // getOrDefault on existing null value returns null AND moves to tail
        check(m.getOrDefault("b", 99) == null, "getOrDefault b null");
        check(keys(m).equals(Arrays.asList(null, "d", "a", "b")), "after getOrDefault b");

        // getOrDefault miss does NOT change order
        check(m.getOrDefault("missing", 99) == 99, "getOrDefault miss");
        check(keys(m).equals(Arrays.asList(null, "d", "a", "b")), "after miss");

        // put update moves to tail
        check(m.put(null, 30) == 3, "put null update");
        check(keys(m).equals(Arrays.asList("d", "a", "b", null)), "after put null");

        // putIfAbsent on existing non-null STILL calls afterNodeAccess in OpenJDK HashMap.putVal
        check(m.putIfAbsent("d", 40) == 4, "putIfAbsent existing");
        check(keys(m).equals(Arrays.asList("a", "b", null, "d")), "after putIfAbsent: " + keys(m));

        // replace(k, v) moves to tail
        check(m.replace("a", 10) == 1, "replace a");
        check(keys(m).equals(Arrays.asList("b", null, "d", "a")), "after replace a: " + keys(m));

        // replace(k, old, new) moves to tail only on match
        check(!m.replace("a", 999, 111), "replace3 miss");
        check(keys(m).equals(Arrays.asList("b", null, "d", "a")), "after replace3 miss");
        check(m.replace("b", null, 20), "replace3 hit");
        check(keys(m).equals(Arrays.asList(null, "d", "a", "b")), "after replace3 hit");

        // replaceAll does NOT reorder
        m.replaceAll((k, v) -> v == null ? -1 : v + 1);
        check(keys(m).equals(Arrays.asList(null, "d", "a", "b")), "after replaceAll");

        // get() of non-tail during iteration triggers CME
        Iterator<String> it = m.keySet().iterator();
        it.next();
        m.get("d");
        boolean cme = false;
        try {
            it.next();
        } catch (ConcurrentModificationException e) {
            cme = true;
        }
        check(cme, "accessOrder get CME");

        // get() of tail does NOT change order or trigger CME
        Iterator<String> it2 = m.keySet().iterator();
        it2.next();
        m.get("d"); // now at tail
        it2.next();

        // LRU removeEldestEntry on put and putAll
        LruMap<String, Integer> lru = new LruMap<>(3, "cache");
        lru.put("k1", 1);
        lru.put("k2", 2);
        lru.put("k3", 3);
        lru.get("k1"); // order: k2, k3, k1
        lru.put("k4", 4); // evicts k2
        check(lru.size() == 3 && !lru.containsKey("k2"), "evicted k2");
        check("k2".equals(lru.lastEvictedKey) && lru.evicted == 1, "evict count 1");
        check(keys(lru).equals(Arrays.asList("k3", "k1", "k4")), "lru order");
        check("cache".equals(lru.tag) && lru.maxSize == 3, "subclass fields");

        LinkedHashMap<String, Integer> batch = new LinkedHashMap<>();
        batch.put("k5", 5);
        batch.put("k6", 6);
        lru.putAll(batch); // evicts k3, k1
        check(keys(lru).equals(Arrays.asList("k4", "k5", "k6")), "lru after putAll: " + keys(lru));
        check(lru.evicted == 3 && "k1".equals(lru.lastEvictedKey), "evict count 3");

        PlainSubMap ps = new PlainSubMap("hello");
        ps.put("x", "y");
        check(ps.extra == 123456789L && "hello".equals(ps.note) && "y".equals(ps.get("x")), "plain subclass");
    }

    private static void testCollisionsTombstonesRehash() {
        LinkedHashMap<CollidingKey, Integer> m = new LinkedHashMap<>();
        List<CollidingKey> expected = new ArrayList<>();
        // Heavy collisions + growth across 8 -> 16 -> 32 -> 64 -> 128 -> 256 -> 512
        for (int i = 0; i < 400; i++) {
            CollidingKey k = new CollidingKey(i, i % 7);
            check(m.put(k, i * 10) == null, "insert " + i);
            expected.add(k);
        }
        check(keys(m).equals(expected), "order after 400 colliding inserts");

        // Delete every 2nd & 3rd entry to produce tombstones, reinsert rotated, trigger rehash
        for (int i = 0; i < 400; i++) {
            if (i % 2 == 0 || i % 3 == 0) {
                CollidingKey k = new CollidingKey(i, i % 7);
                check(m.remove(k) == i * 10, "remove " + i);
                expected.remove(k);
            }
        }
        check(m.size() == expected.size() && keys(m).equals(expected), "after deletes");

        // Repeated delete+reinsert at steady size (tombstone compaction rehash)
        for (int round = 0; round < 3; round++) {
            List<CollidingKey> toMove = new ArrayList<>(expected.subList(0, 40));
            for (CollidingKey k : toMove) {
                check(m.remove(k) != null, "round remove");
                expected.remove(k);
                CollidingKey nk = new CollidingKey(1000 * (round + 1) + k.id, k.bucket);
                m.put(nk, nk.id);
                expected.add(nk);
            }
        }
        check(keys(m).equals(expected), "after tombstone rounds");
        for (CollidingKey k : expected) {
            check(m.containsKey(k), "contains " + k);
        }
        // Delete everything down to empty
        for (CollidingKey k : expected) {
            check(m.remove(k) != null, "drain");
        }
        check(m.isEmpty() && keys(m).isEmpty(), "drained empty");
    }

    private static void testIteratorsSequencedAndCme() {
        LinkedHashMap<String, Integer> m = new LinkedHashMap<>();
        for (int i = 0; i < 20; i++) m.put("k" + i, i);

        SequencedSet<String> sk = m.sequencedKeySet();
        check("k0".equals(sk.getFirst()) && "k19".equals(sk.getLast()), "first/last");
        SequencedSet<String> rev = sk.reversed();
        check("k19".equals(rev.getFirst()) && "k0".equals(rev.getLast()), "rev first/last");

        List<String> revList = toList(rev.iterator());
        check(revList.size() == 20 && "k19".equals(revList.get(0)) && "k0".equals(revList.get(19)), "rev list");

        // Remove evens via forward entrySet iterator
        Iterator<Map.Entry<String, Integer>> eit = m.entrySet().iterator();
        boolean iseBefore = false;
        try { eit.remove(); } catch (IllegalStateException e) { iseBefore = true; }
        check(iseBefore, "remove before next ISE");
        while (eit.hasNext()) {
            Map.Entry<String, Integer> e = eit.next();
            if (e.getValue() % 2 == 0) {
                eit.remove();
                boolean iseDouble = false;
                try { eit.remove(); } catch (IllegalStateException ex) { iseDouble = true; }
                check(iseDouble, "double remove ISE");
            }
        }
        boolean nsee = false;
        try { eit.next(); } catch (NoSuchElementException e) { nsee = true; }
        check(nsee, "next past end NSEE");

        // Remove multiples of 3 via reversed sequencedKeySet iterator
        Iterator<String> rit = m.sequencedKeySet().reversed().iterator();
        List<String> seenRev = new ArrayList<>();
        while (rit.hasNext()) {
            String k = rit.next();
            seenRev.add(k);
            int v = Integer.parseInt(k.substring(1));
            if (v % 3 == 0) rit.remove();
        }
        check(seenRev.equals(Arrays.asList("k19", "k17", "k15", "k13", "k11", "k9", "k7", "k5", "k3", "k1")),
              "seenRev: " + seenRev);
        check(keys(m).equals(Arrays.asList("k1", "k5", "k7", "k11", "k13", "k17", "k19")),
              "after rev remove: " + keys(m));

        // Remove via values iterator (including head and tail)
        Iterator<Integer> vit = m.values().iterator();
        while (vit.hasNext()) {
            int v = vit.next();
            if (v == 1 || v == 19) vit.remove();
        }
        check(keys(m).equals(Arrays.asList("k5", "k7", "k11", "k13", "k17")), "after val remove");

        // removeFirst / removeLast on sequencedKeySet & reversed
        check("k5".equals(sk.removeFirst()), "removeFirst");
        check("k17".equals(sk.removeLast()), "removeLast");
        check("k13".equals(rev.removeFirst()), "rev removeFirst");
        check("k7".equals(rev.removeLast()), "rev removeLast");
        check(keys(m).equals(Arrays.asList("k11")), "only k11 left");

        // CME on reversed iterator
        m.put("k12", 12);
        Iterator<String> rit2 = m.sequencedKeySet().reversed().iterator();
        check("k12".equals(rit2.next()), "rit2 k12");
        m.put("k14", 14);
        boolean cmeRev = false;
        try { rit2.next(); } catch (ConcurrentModificationException e) { cmeRev = true; }
        check(cmeRev, "rev iter CME");

        // Exhausted iterator stays exhausted after rehash
        Iterator<String> doneIt = m.keySet().iterator();
        while (doneIt.hasNext()) doneIt.next();
        for (int i = 0; i < 64; i++) m.put("grow" + i, i);
        check(!doneIt.hasNext(), "exhausted iter stays false after rehash");

        // Synchronized reversed sequencedKeySet snapshot
        Map<String, Integer> syncMap = Collections.synchronizedMap(new LinkedHashMap<>());
        syncMap.put("s1", 1);
        syncMap.put("s2", 2);
        check(toList(syncMap.keySet().iterator()).equals(Arrays.asList("s1", "s2")), "sync order");
    }

    @SuppressWarnings("unchecked")
    private static void testClonePutAllSetsAndEnumSet() {
        LinkedHashMap<String, Integer> orig = new LinkedHashMap<>();
        orig.put("c", 3);
        orig.put("a", 1);
        orig.put("b", 2);
        LinkedHashMap<String, Integer> copy = (LinkedHashMap<String, Integer>) orig.clone();
        check(keys(copy).equals(Arrays.asList("c", "a", "b")), "clone order");
        copy.put("d", 4);
        check(orig.size() == 3 && copy.size() == 4, "clone independence");

        // Self putAll
        orig.putAll(orig);
        check(keys(orig).equals(Arrays.asList("c", "a", "b")), "self putAll");

        // LinkedHashSet & addAll order preservation
        LinkedHashSet<String> s1 = new LinkedHashSet<>();
        s1.add("z"); s1.add("m"); s1.add("a"); s1.add(null);
        LinkedHashSet<String> s2 = new LinkedHashSet<>();
        s2.addAll(s1);
        check(toList(s2.iterator()).equals(Arrays.asList("z", "m", "a", null)), "LinkedHashSet addAll order");

        // EnumSet.copyOf(LinkedHashSet) must not read union linked.head/tail as enum_elem_type
        LinkedHashSet<Color> emptyColors = new LinkedHashSet<>();
        boolean iaeEmpty = false;
        try { EnumSet.copyOf(emptyColors); } catch (IllegalArgumentException e) { iaeEmpty = true; }
        check(iaeEmpty, "EnumSet.copyOf empty LinkedHashSet IAE");
        LinkedHashSet<Color> colors = new LinkedHashSet<>();
        colors.add(Color.BLUE);
        colors.add(Color.RED);
        EnumSet<Color> es = EnumSet.copyOf(colors);
        check(es.size() == 2 && es.contains(Color.RED) && es.contains(Color.BLUE), "EnumSet.copyOf LinkedHashSet");

        // CopyOnWriteArraySet (uses LinkedHashMap backing internally)
        CopyOnWriteArraySet<String> cow = new CopyOnWriteArraySet<>();
        cow.add("p"); cow.add("q"); cow.add("p");
        check(toList(cow.iterator()).equals(Arrays.asList("p", "q")), "cow order");
    }

    private static void testGcStress() {
        List<LinkedHashMap<String, String>> keep = new ArrayList<>();
        for (int i = 0; i < 64; i++) {
            LinkedHashMap<String, String> m = new LinkedHashMap<>();
            for (int j = 0; j < 20; j++) {
                m.put("keep_key_" + i + "_" + j, "keep_val_" + (i * 31 + j));
            }
            keep.add(m);
        }
        // Churn thousands of short-lived LinkedHashMaps & LinkedHashSets across multiple STW GC cycles
        int checksum = 0;
        for (int r = 0; r < 12000; r++) {
            LinkedHashMap<String, String> tmp = new LinkedHashMap<>(8, 0.75f, (r & 1) == 0);
            for (int j = 0; j < 12; j++) {
                tmp.put("t" + r + "_" + j, "v" + (r + j));
            }
            tmp.get("t" + r + "_3");
            tmp.remove("t" + r + "_5");
            for (Map.Entry<String, String> e : tmp.entrySet()) {
                checksum ^= e.getKey().length() + e.getValue().length();
            }
            if ((r & 3) == 0) {
                Set<String> s = new LinkedHashSet<>();
                s.add("s" + r);
                s.add("s" + (r + 1));
                checksum += s.size();
            }
        }
        check(checksum != 0x12345679, "use checksum");
        // Verify all surviving maps retained exact keys, values, and order
        for (int i = 0; i < 64; i++) {
            LinkedHashMap<String, String> m = keep.get(i);
            check(m.size() == 20, "gc survivor size " + i);
            int j = 0;
            for (Map.Entry<String, String> e : m.entrySet()) {
                check(("keep_key_" + i + "_" + j).equals(e.getKey()), "gc survivor key");
                check(("keep_val_" + (i * 31 + j)).equals(e.getValue()), "gc survivor val");
                j++;
            }
        }
    }

    @SuppressWarnings("unchecked")
    private static void testLruCloneCopyCtorAndReentrantCme() {
        // Copy-ctor on LruMap must not fire removeEldestEntry before subclass fields init.
        LinkedHashMap<String, Integer> seed = new LinkedHashMap<>();
        seed.put("a", 1); seed.put("b", 2); seed.put("c", 3); seed.put("d", 4);
        LruMap<String, Integer> copied = new LruMap<>(seed, 2, "copy");
        check(copied.evicted == 0, "copy-ctor no evict");
        check("copy".equals(copied.tag) && copied.maxSize == 2, "copy-ctor fields");
        check(keys(copied).equals(Arrays.asList("a", "b", "c", "d")), "copy-ctor order: " + keys(copied));
        copied.put("e", 5);
        check(copied.evicted == 1 && "a".equals(copied.lastEvictedKey), "copy-ctor post-put evict");
        check(keys(copied).equals(Arrays.asList("b", "c", "d", "e")), "copy-ctor post-put order");

        // Copy-ctor from non-McjMapBase map (iterator fallback, evict=false).
        LruMap<String, Integer> fromSingleton = new LruMap<>(Collections.singletonMap("s", 9), 1, "one");
        check(fromSingleton.evicted == 0 && fromSingleton.size() == 1 && fromSingleton.get("s") == 9,
              "copy-ctor singleton");
        fromSingleton.put("t", 10);
        check(fromSingleton.evicted == 1 && "s".equals(fromSingleton.lastEvictedKey), "singleton post-put evict");

        // clone() on LruMap must not fire removeEldestEntry before subclass fields are copied.
        LruMap<String, Integer> lru = new LruMap<>(3, "orig");
        lru.put("x", 1); lru.put("y", 2); lru.put("z", 3); lru.put("w", 4);
        check(lru.evicted == 1 && "x".equals(lru.lastEvictedKey), "lru pre-clone evict");
        LruMap<String, Integer> cloned = (LruMap<String, Integer>) lru.clone();
        check(cloned.evicted == 1 && "orig".equals(cloned.tag) && cloned.maxSize == 3, "clone fields");
        check(keys(cloned).equals(Arrays.asList("y", "z", "w")), "clone order: " + keys(cloned));
        cloned.put("q", 5);
        check(cloned.evicted == 2 && "y".equals(cloned.lastEvictedKey), "clone post-put evict");
        check(keys(cloned).equals(Arrays.asList("z", "w", "q")), "clone post-put order");
        check(lru.evicted == 1 && keys(lru).equals(Arrays.asList("y", "z", "w")), "clone independent");

        // clone() override calling super.clone() exercises mcjc_clone_subobj -> clone_subobj_map.
        LruMapCloneOverride<String, Integer> lruOv = new LruMapCloneOverride<>(2, "ov");
        lruOv.put("m", 1); lruOv.put("n", 2);
        LruMapCloneOverride<String, Integer> clonedOv = (LruMapCloneOverride<String, Integer>) lruOv.clone();
        check(clonedOv.evicted == 0 && "ov".equals(clonedOv.tag) && clonedOv.maxSize == 2, "cloneOv fields");
        check(keys(clonedOv).equals(Arrays.asList("m", "n")), "cloneOv order");
        clonedOv.put("p", 3);
        check(clonedOv.evicted == 1 && "m".equals(clonedOv.lastEvictedKey), "cloneOv post-put evict");
        check(lruOv.size() == 2 && lruOv.evicted == 0, "cloneOv independent");

        // Re-entrant forEach triggering flat_rehash throws CME (no UAF/crash).
        LinkedHashMap<String, Integer> fe = new LinkedHashMap<>();
        fe.put("a", 1); fe.put("b", 2); fe.put("c", 3);
        boolean threw = false;
        try {
            fe.forEach((k, v) -> {
                if ("a".equals(k)) {
                    for (int i = 0; i < 32; i++) fe.put("grow_" + i, i);
                }
            });
        } catch (ConcurrentModificationException e) {
            threw = true;
        }
        check(threw, "forEach rehash CME");
        check(fe.size() == 35 && fe.get("grow_31") == 31, "forEach map intact");

        // Re-entrant forEach mutating on last element throws CME.
        LinkedHashMap<String, Integer> feLast = new LinkedHashMap<>();
        feLast.put("a", 1); feLast.put("b", 2);
        threw = false;
        try {
            feLast.forEach((k, v) -> { if ("b".equals(k)) feLast.put("c", 3); });
        } catch (ConcurrentModificationException e) {
            threw = true;
        }
        check(threw, "forEach last-elem CME");

        // Re-entrant accessOrder forEach calling get(non-tail) throws CME.
        LinkedHashMap<String, Integer> feAo = new LinkedHashMap<>(4, 0.75f, true);
        feAo.put("a", 1); feAo.put("b", 2);
        threw = false;
        try {
            feAo.forEach((k, v) -> { if ("a".equals(k)) feAo.get("a"); });
        } catch (ConcurrentModificationException e) {
            threw = true;
        }
        check(threw, "forEach accessOrder CME");

        // Re-entrant replaceAll triggering flat_rehash throws CME and leaves table valid.
        LinkedHashMap<String, Integer> ra = new LinkedHashMap<>();
        ra.put("a", 1); ra.put("b", 2); ra.put("c", 3);
        threw = false;
        try {
            ra.replaceAll((k, v) -> {
                if ("a".equals(k)) {
                    for (int i = 0; i < 32; i++) ra.put("rg_" + i, i);
                }
                return v + 100;
            });
        } catch (ConcurrentModificationException e) {
            threw = true;
        }
        check(threw, "replaceAll rehash CME");
        Integer rg31 = ra.get("rg_31");
        check(ra.size() == 35 && rg31 != null && (rg31 == 31 || rg31 == 131), "replaceAll map intact");

        // Re-entrant replaceAll removing on last element throws CME.
        LinkedHashMap<String, Integer> raLast = new LinkedHashMap<>();
        raLast.put("a", 1); raLast.put("b", 2);
        threw = false;
        try {
            raLast.replaceAll((k, v) -> {
                if ("b".equals(k)) raLast.remove("a");
                return v + 1;
            });
        } catch (ConcurrentModificationException e) {
            threw = true;
        }
        check(threw, "replaceAll last-elem CME");
    }

    public static void main(String[] args) {
        testBasicAndNulls();
        testAccessOrderAndLru();
        testCollisionsTombstonesRehash();
        testIteratorsSequencedAndCme();
        testClonePutAllSetsAndEnumSet();
        testLruCloneCopyCtorAndReentrantCme();
        testGcStress();
        System.out.println("LINKED_HASH_MAP_FLAT_OK");
    }
}
