import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Comparator;
import java.util.ConcurrentModificationException;
import java.util.EnumSet;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.NavigableMap;
import java.util.NoSuchElementException;
import java.util.Set;
import java.util.SortedMap;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.concurrent.ConcurrentSkipListMap;
import java.util.concurrent.ConcurrentSkipListSet;

public final class TreeMapCompactTest {
    private enum SmallEnum { A, B, C, D, E }

    private enum BigEnum {
        E00, E01, E02, E03, E04, E05, E06, E07, E08, E09,
        E10, E11, E12, E13, E14, E15, E16, E17, E18, E19,
        E20, E21, E22, E23, E24, E25, E26, E27, E28, E29,
        E30, E31, E32, E33, E34, E35, E36, E37, E38, E39,
        E40, E41, E42, E43, E44, E45, E46, E47, E48, E49,
        E50, E51, E52, E53, E54, E55, E56, E57, E58, E59,
        E60, E61, E62, E63, E64, E65, E66, E67, E68, E69
    }

    private static final class TaggedKey {
        final int rank;
        final String label;
        TaggedKey(int rank, String label) { this.rank = rank; this.label = label; }
    }

    private static final class BadKey implements Comparable<BadKey> {
        final int v;
        final int id;
        BadKey(int v, int id) { this.v = v; this.id = id; }
        @Override public int compareTo(BadKey o) { return this.v - o.v; }
    }

    private static class SubTreeMap<K, V> extends TreeMap<K, V> {
        final String tag;
        int count;
        SubTreeMap(String tag, int count) {
            this.tag = tag;
            this.count = count;
        }
        SubTreeMap(Comparator<? super K> cmp, String tag, int count) {
            super(cmp);
            this.tag = tag;
            this.count = count;
        }
    }

    private static final class SubTreeMapCloneOverride<K, V> extends SubTreeMap<K, V> {
        SubTreeMapCloneOverride(String tag, int count) { super(tag, count); }
        @Override public Object clone() { return super.clone(); }
    }

    private static final class BoomException extends RuntimeException {
        BoomException(String m) { super(m); }
    }

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static <T> List<T> toList(Iterator<T> it) {
        List<T> out = new ArrayList<>();
        while (it.hasNext()) out.add(it.next());
        return out;
    }

    private static void testEmptyAndNpe() {
        TreeMap<Object, String> tm = new TreeMap<>();
        check(tm.isEmpty() && tm.size() == 0, "empty");
        check(tm.get("x") == null && !tm.containsKey("x") && tm.remove("x") == null, "empty lookups");
        check(tm.firstEntry() == null && tm.lastEntry() == null, "empty entries");
        check(tm.pollFirstEntry() == null && tm.pollLastEntry() == null, "empty poll");
        check(tm.ceilingKey("a") == null && tm.higherKey("a") == null, "empty ceil/high");
        check(tm.floorKey("a") == null && tm.lowerKey("a") == null && tm.floorEntry("a") == null, "empty floor/low");

        boolean threw = false;
        try { tm.firstKey(); } catch (NoSuchElementException e) { threw = true; }
        check(threw, "empty firstKey NSEE");
        threw = false;
        try { tm.lastKey(); } catch (NoSuchElementException e) { threw = true; }
        check(threw, "empty lastKey NSEE");
        threw = false;
        try { tm.get(null); } catch (NullPointerException e) { threw = true; }
        check(threw, "empty get(null) NPE");
        threw = false;
        try { tm.containsKey(null); } catch (NullPointerException e) { threw = true; }
        check(threw, "empty containsKey(null) NPE");
        threw = false;
        try { tm.remove(null); } catch (NullPointerException e) { threw = true; }
        check(threw, "empty remove(null) NPE");
        threw = false;
        try { tm.put(null, "v"); } catch (NullPointerException e) { threw = true; }
        check(threw, "empty put(null) NPE");
        threw = false;
        try { tm.put(new Object(), "v"); } catch (ClassCastException e) { threw = true; }
        check(threw, "empty put non-Comparable CCE");
        check(tm.isEmpty(), "still empty after CCE");

        // Empty-map iterator stays exhausted on hasNext, throws CME on next after put.
        Iterator<Object> it = tm.keySet().iterator();
        tm.clear(); // empty clear must not bump modCount
        check(!it.hasNext(), "empty iter after empty clear");
        tm.put("a", "1");
        threw = false;
        try { tm.ceilingKey(null); } catch (NullPointerException e) { threw = true; }
        check(threw, "non-empty ceilingKey(null) NPE");
        check(!it.hasNext(), "empty iter hasNext after put");
        threw = false;
        try { it.next(); } catch (NoSuchElementException | ConcurrentModificationException e) { threw = true; }
        check(threw, "empty iter next throws after put");

        TreeSet<String> ts = new TreeSet<>();
        check(ts.isEmpty() && ts.pollFirst() == null && ts.pollLast() == null, "empty TreeSet");
        check(toList(ts.descendingIterator()).isEmpty(), "empty descendingIterator");
    }

    private static void verifySortedInts(TreeMap<Integer, Integer> tm, int expectedCount) {
        check(tm.size() == expectedCount, "size " + tm.size() + " != " + expectedCount);
        Integer prev = null;
        int seen = 0;
        for (Map.Entry<Integer, Integer> e : tm.entrySet()) {
            Integer k = e.getKey();
            check(prev == null || prev.compareTo(k) < 0, "sorted order at " + k);
            check(e.getValue().intValue() == k.intValue() * 10, "val match at " + k);
            prev = k;
            seen++;
        }
        check(seen == expectedCount, "seen " + seen);
        if (expectedCount > 0) {
            List<Integer> fwd = toList(tm.keySet().iterator());
            List<Integer> rev = toList(tm.navigableKeySet().descendingIterator());
            Collections.reverse(rev);
            check(fwd.equals(rev), "desc equals reversed fwd at " + expectedCount);
        }
    }

    private static void testSizesAndPromotion() {
        TreeMap<Integer, Integer> tm = new TreeMap<>();
        // Insert out of order across 0, 1, 2, 4, 8, 16, 32, 63, 64, 65, 120.
        int[] order = new int[120];
        for (int i = 0; i < 120; i++) order[i] = (i * 37 + 13) % 120;
        for (int i = 0; i < 64; i++) {
            int k = order[i];
            check(tm.put(k, k * 10) == null, "new insert " + k);
            if (i == 0 || i == 1 || i == 2 || i == 3 || i == 4 || i == 7 || i == 15 || i == 31 || i == 62 || i == 63) {
                verifySortedInts(tm, i + 1);
            }
        }
        // Update existing at size 64 must not change size or bump modCount.
        Iterator<Integer> it64 = tm.keySet().iterator();
        check(it64.hasNext(), "it64 hasNext");
        int k0 = order[0];
        check(tm.put(k0, k0 * 10 + 1) == k0 * 10, "update at 64");
        check(tm.put(k0, k0 * 10) == k0 * 10 + 1, "restore at 64");
        check(it64.next() != null, "it64 no CME on value update");

        // Promote 64 -> 65: open iterator must throw CME on next().
        check(tm.put(order[64], order[64] * 10) == null, "insert 65th");
        boolean threw = false;
        try { it64.next(); } catch (ConcurrentModificationException e) { threw = true; }
        check(threw, "it64 CME after 64->65 promotion");
        verifySortedInts(tm, 65);

        for (int i = 65; i < 120; i++) {
            int k = order[i];
            check(tm.put(k, k * 10) == null, "insert " + k);
        }
        verifySortedInts(tm, 120);
        check(tm.firstKey() == 0 && tm.lastKey() == 119, "first/last 120");
        check(tm.get(64) == 640 && tm.get(120) == null && !tm.containsKey(-1), "lookups 120");

        // Drain 120 -> 0 in shuffled order, checking boundaries.
        for (int i = 0; i < 120; i++) {
            int k = order[119 - i];
            check(tm.remove(k) == k * 10, "remove " + k);
            int rem = 119 - i;
            if (rem == 65 || rem == 64 || rem == 63 || rem == 1 || rem == 0) {
                verifySortedInts(tm, rem);
            }
        }
        check(tm.isEmpty() && tm.size() == 0, "drained to 0");
        threw = false;
        try { tm.firstKey(); } catch (NoSuchElementException e) { threw = true; }
        check(threw, "drained firstKey NSEE");

        // Re-populate after drain to 0 and test clear().
        for (int i = 69; i >= 0; i--) tm.put(i, i * 10);
        verifySortedInts(tm, 70);
        tm.clear();
        check(tm.isEmpty() && tm.firstEntry() == null && tm.get(0) == null, "cleared promoted");
        tm.put(5, 50);
        check(tm.size() == 1 && tm.firstKey() == 5, "reuse after clear");
    }

    @SuppressWarnings("unchecked")
    private static void testComparatorNullsIdentityAndExceptions() {
        Comparator<String> nullsFirst = (a, b) ->
            a == null ? (b == null ? 0 : -1) : (b == null ? 1 : a.compareTo(b));
        // Small (<= 64) and promoted (> 64) with null keys.
        for (int n : new int[] { 10, 75 }) {
            TreeMap<String, Integer> m = new TreeMap<>(nullsFirst);
            check(m.get(null) == null && !m.containsKey(null), "empty null get " + n);
            m.put("m", 1);
            m.put(null, 0);
            m.put("a", 2);
            for (int i = 0; i < n; i++) m.put(String.format("k%03d", i), i + 10);
            check(m.firstKey() == null && m.get(null) == 0 && m.containsKey(null), "null first " + n);
            check(m.ceilingKey(null) == null && "a".equals(m.higherKey(null)), "null ceil/high " + n);
            check(m.floorKey(null) == null && m.lowerKey(null) == null, "null floor/low " + n);
            check(m.lowerKey("a") == null && m.floorEntry("a").getKey().equals("a"), "a lower/floor " + n);
            check(m.remove(null) == 0 && !m.containsKey(null) && "a".equals(m.firstKey()), "null remove " + n);
            m.put(null, 99);
            check(m.pollFirstEntry().getKey() == null && "a".equals(m.firstKey()), "null pollFirst " + n);
        }

        // Comparator returning 0 updates value without replacing key identity.
        Comparator<TaggedKey> byRank = (a, b) -> Integer.compare(a.rank, b.rank);
        for (int extra : new int[] { 5, 70 }) {
            TreeMap<TaggedKey, String> m = new TreeMap<>(byRank);
            TaggedKey k1 = new TaggedKey(42, "first");
            TaggedKey k2 = new TaggedKey(42, "second");
            m.put(k1, "v1");
            for (int i = 0; i < extra; i++) m.put(new TaggedKey(100 + i, "x" + i), "vx");
            check("v1".equals(m.put(k2, "v2")), "dup rank put " + extra);
            check(m.size() == 1 + extra, "dup rank size " + extra);
            Map.Entry<TaggedKey, String> fe = m.firstEntry();
            check(fe.getKey() == k1 && "v2".equals(fe.getValue()), "key identity preserved " + extra);
        }

        // Comparator throwing during put leaves map consistent (small and promoted).
        final int[] failOn = { -1 };
        Comparator<Integer> throwingCmp = (a, b) -> {
            if (a.intValue() == failOn[0] || b.intValue() == failOn[0]) throw new BoomException("boom");
            // Allocate a tiny object to exercise GC safepoints inside comparator.
            String s = new String("c" + a + ":" + b);
            if (s.length() == 0) return 0;
            return Integer.compare(a, b);
        };
        for (int base : new int[] { 5, 65 }) {
            TreeMap<Integer, Integer> m = new TreeMap<>(throwingCmp);
            for (int i = 0; i < base; i++) m.put(i, i);
            failOn[0] = 999;
            boolean threw = false;
            try { m.put(999, 999); } catch (BoomException e) { threw = true; }
            check(threw, "comparator throw at " + base);
            failOn[0] = -1;
            check(m.size() == base && !m.containsKey(999), "map intact after throw at " + base);
        }

        // Re-entrant comparator inserting into a small TreeMap during get()/put().
        final TreeMap<Integer, String>[] box = new TreeMap[1];
        final boolean[] armed = { false };
        Comparator<Integer> reentrantCmp = (a, b) -> {
            if (armed[0] && b.intValue() == 50) {
                armed[0] = false;
                for (int i = 0; i < 10; i++) box[0].put(200 + i, "r" + i);
            }
            return Integer.compare(a, b);
        };
        TreeMap<Integer, String> rm = new TreeMap<>(reentrantCmp);
        box[0] = rm;
        rm.put(10, "a"); rm.put(50, "b"); rm.put(90, "c");
        armed[0] = true;
        check("b".equals(rm.get(50)), "re-entrant get hit after grow");
        check(rm.size() == 13 && "r9".equals(rm.get(209)), "re-entrant inserts present");
    }

    private static void testNavigableAndRange() {
        for (int n : new int[] { 20, 80 }) {
            TreeMap<Integer, String> m = new TreeMap<>();
            for (int i = 0; i < n; i++) m.put(i * 2, "v" + (i * 2)); // even keys 0, 2, ..., 2n-2
            check(m.ceilingKey(-1) == 0 && m.ceilingKey(4) == 4 && m.ceilingKey(5) == 6, "ceil " + n);
            check(m.ceilingKey(2 * n) == null, "ceil past " + n);
            check(m.higherKey(-1) == 0 && m.higherKey(4) == 6 && m.higherKey(2 * n - 2) == null, "high " + n);
            check(m.floorKey(-1) == null && m.floorKey(4) == 4 && m.floorKey(5) == 4, "floor " + n);
            check(m.floorKey(999) == 2 * n - 2, "floor past " + n);
            check(m.lowerKey(0) == null && m.lowerKey(4) == 2 && m.lowerKey(5) == 4, "low " + n);
            Map.Entry<Integer, String> fe = m.floorEntry(5);
            check(fe != null && fe.getKey() == 4 && "v4".equals(fe.getValue()), "floorEntry " + n);
            check(m.floorEntry(-1) == null, "floorEntry null " + n);

            SortedMap<Integer, String> sub = m.subMap(4, 10);
            check(toList(sub.keySet().iterator()).equals(Arrays.asList(4, 6, 8)), "subMap " + n);
            check(m.subMap(10, 10).isEmpty(), "subMap empty " + n);
            boolean threw = false;
            try { m.subMap(12, 4); } catch (IllegalArgumentException e) { threw = true; }
            check(threw, "subMap IAE " + n);

            check(toList(m.headMap(6).keySet().iterator()).equals(Arrays.asList(0, 2, 4)), "headMap " + n);
            check(toList(m.tailMap(2 * n - 4).keySet().iterator()).equals(Arrays.asList(2 * n - 4, 2 * n - 2)),
                  "tailMap " + n);

            NavigableMap<Integer, String> desc = m.descendingMap();
            check(desc.size() == n && desc.firstKey() == 2 * n - 2 && desc.lastKey() == 0, "descMap " + n);

            TreeSet<Integer> ts = new TreeSet<>(m.keySet());
            check(ts.ceiling(5) == 6 && ts.higher(4) == 6 && ts.floor(5) == 4 && ts.lower(4) == 2, "ts nav " + n);
            check(toList(ts.subSet(4, 10).iterator()).equals(Arrays.asList(4, 6, 8)), "ts subSet " + n);
            check(toList(ts.headSet(4).iterator()).equals(Arrays.asList(0, 2)), "ts headSet " + n);
            check(toList(ts.tailSet(2 * n - 4).iterator()).equals(Arrays.asList(2 * n - 4, 2 * n - 2)),
                  "ts tailSet " + n);
            check(ts.pollFirst() == 0 && ts.pollLast() == 2 * n - 2 && ts.size() == n - 2, "ts poll " + n);

            Map.Entry<Integer, String> pf = m.pollFirstEntry();
            Map.Entry<Integer, String> pl = m.pollLastEntry();
            check(pf.getKey() == 0 && pl.getKey() == 2 * n - 2 && m.size() == n - 2, "tm poll " + n);
        }
    }

    private static void testIteratorsCmeAndBadKey() {
        for (int n : new int[] { 1, 5, 64, 70 }) {
            // Forward remove even elements, checking ISE before next / double remove.
            TreeMap<Integer, Integer> m = new TreeMap<>();
            for (int i = 0; i < n; i++) m.put(i, i * 2);
            Iterator<Integer> it = m.keySet().iterator();
            boolean threw = false;
            try { it.remove(); } catch (IllegalStateException e) { threw = true; }
            check(threw, "remove before next ISE " + n);
            int expected = 0;
            while (it.hasNext()) {
                int k = it.next();
                check(k == expected++, "fwd seq " + n);
                if ((k & 1) == 0) {
                    it.remove();
                    threw = false;
                    try { it.remove(); } catch (IllegalStateException e) { threw = true; }
                    check(threw, "double remove ISE " + n);
                }
            }
            check(m.size() == n / 2, "fwd remaining " + n);

            // Reversed remove all elements via descendingIterator().
            TreeSet<Integer> ts = new TreeSet<>();
            for (int i = 0; i < n; i++) ts.add(i);
            Iterator<Integer> dit = ts.descendingIterator();
            expected = n - 1;
            while (dit.hasNext()) {
                check(dit.next() == expected--, "rev seq " + n);
                dit.remove();
            }
            check(ts.isEmpty(), "rev drained " + n);

            // entrySet & values iterator remove.
            TreeMap<Integer, Integer> m2 = new TreeMap<>();
            for (int i = 0; i < n; i++) m2.put(i, i + 100);
            Iterator<Integer> vit = m2.values().iterator();
            while (vit.hasNext()) {
                if (vit.next() % 3 == 0) vit.remove();
            }
            for (Integer v : m2.values()) check(v % 3 != 0, "val removed " + n);
            Iterator<Map.Entry<Integer, Integer>> eit = m2.entrySet().iterator();
            while (eit.hasNext()) {
                eit.next();
                eit.remove();
            }
            check(m2.isEmpty(), "entrySet drained " + n);
        }

        // Non-asymmetric BadKey across > 64 entries.
        TreeSet<BadKey> bad = new TreeSet<>();
        bad.add(new BadKey(0, 0));
        bad.add(new BadKey(1, 1));
        bad.add(new BadKey(Integer.MIN_VALUE, 2));
        for (int i = 2; i < 72; i++) bad.add(new BadKey(i, i + 1));
        int init = bad.size();
        int removed = 0;
        Iterator<BadKey> bit = bad.iterator();
        while (bit.hasNext() && removed <= init) {
            bit.next();
            bit.remove();
            removed++;
        }
        check(bad.isEmpty() && removed == init, "bad key drained " + init);

        // CME on clear() mid-iteration (small and promoted).
        for (int n : new int[] { 5, 70 }) {
            TreeMap<Integer, Integer> m = new TreeMap<>();
            for (int i = 0; i < n; i++) m.put(i, i);
            Iterator<Integer> it = m.keySet().iterator();
            it.next();
            m.clear();
            check(it.hasNext(), "clear mid-iter hasNext " + n);
            boolean threw = false;
            try { it.next(); } catch (ConcurrentModificationException e) { threw = true; }
            check(threw, "clear mid-iter next CME " + n);
        }
    }

    private static void testReentrantForEachAndReplaceAll() {
        for (int n : new int[] { 4, 64, 70 }) {
            TreeMap<Integer, Integer> fe = new TreeMap<>();
            for (int i = 0; i < n; i++) fe.put(i, i);
            boolean threw = false;
            try {
                fe.forEach((k, v) -> {
                    if (k == 0) fe.put(999, 999);
                });
            } catch (ConcurrentModificationException e) {
                threw = true;
            }
            check(threw, "forEach CME " + n);

            TreeMap<Integer, Integer> feLast = new TreeMap<>();
            for (int i = 0; i < n; i++) feLast.put(i, i);
            threw = false;
            try {
                feLast.forEach((k, v) -> {
                    if (k == n - 1) feLast.put(999, 999);
                });
            } catch (ConcurrentModificationException e) {
                threw = true;
            }
            check(threw, "forEach last CME " + n);

            TreeMap<Integer, Integer> ra = new TreeMap<>();
            for (int i = 0; i < n; i++) ra.put(i, i);
            threw = false;
            try {
                ra.replaceAll((k, v) -> {
                    if (k == 0) {
                        for (int j = 0; j < 10; j++) ra.put(1000 + j, j);
                    }
                    return v + 100;
                });
            } catch (ConcurrentModificationException e) {
                threw = true;
            }
            check(threw, "replaceAll CME " + n);
            check(ra.size() == n + 10 && ra.containsKey(1009), "replaceAll intact " + n);
        }
    }

    private static void testEnumSet() {
        EnumSet<SmallEnum> empty = EnumSet.noneOf(SmallEnum.class);
        check(empty.isEmpty(), "es empty");
        EnumSet<SmallEnum> all = EnumSet.complementOf(empty);
        check(all.size() == 5 && toList(all.iterator()).equals(Arrays.asList(SmallEnum.values())), "es all");
        EnumSet<SmallEnum> copyEmpty = EnumSet.copyOf(empty);
        check(EnumSet.complementOf(copyEmpty).size() == 5, "es copyEmpty");
        EnumSet<SmallEnum> sub = EnumSet.of(SmallEnum.D, SmallEnum.B);
        check(toList(sub.iterator()).equals(Arrays.asList(SmallEnum.B, SmallEnum.D)), "es order");
        check(toList(EnumSet.complementOf(sub).iterator()).equals(
                Arrays.asList(SmallEnum.A, SmallEnum.C, SmallEnum.E)), "es comp");
        check(toList(EnumSet.range(SmallEnum.B, SmallEnum.D).iterator()).equals(
                Arrays.asList(SmallEnum.B, SmallEnum.C, SmallEnum.D)), "es range");
        EnumSet<SmallEnum> cloned = EnumSet.copyOf(sub);
        cloned.add(SmallEnum.A);
        check(sub.size() == 2 && cloned.size() == 3, "es copyOf");

        // BigEnum (70 constants > 64 promotion threshold).
        EnumSet<BigEnum> bigAll = EnumSet.allOf(BigEnum.class);
        check(bigAll.size() == 70, "bigAll size");
        check(toList(bigAll.iterator()).equals(Arrays.asList(BigEnum.values())), "bigAll order");
        EnumSet<BigEnum> bigPair = EnumSet.of(BigEnum.E69, BigEnum.E00);
        EnumSet<BigEnum> bigComp = EnumSet.complementOf(bigPair);
        check(bigComp.size() == 68 && !bigComp.contains(BigEnum.E00) && !bigComp.contains(BigEnum.E69), "bigComp");
        EnumSet<BigEnum> bigRange = EnumSet.range(BigEnum.E62, BigEnum.E66);
        check(bigRange.size() == 5 && bigRange.contains(BigEnum.E64), "bigRange");
    }

    @SuppressWarnings("unchecked")
    private static void testCloneAndMapOps() {
        // Small clone() performs 0 comparator calls (matches OpenJDK buildFromSorted).
        final int[] calls = { 0 };
        Comparator<Integer> counting = (a, b) -> { calls[0]++; return Integer.compare(a, b); };
        TreeMap<Integer, String> small = new TreeMap<>(counting);
        for (int i = 0; i < 16; i++) small.put(i, "v" + i);
        int before = calls[0];
        TreeMap<Integer, String> smallClone = (TreeMap<Integer, String>) small.clone();
        check(calls[0] == before, "small clone 0 cmp calls: " + (calls[0] - before));
        check(smallClone.size() == 16 && smallClone.comparator() == counting, "small clone meta");
        smallClone.put(100, "x");
        check(!small.containsKey(100), "small clone independent");

        // Promoted clone() with null key and comparator.
        Comparator<String> nullsFirstRev = (a, b) ->
            a == null ? (b == null ? 0 : -1) : (b == null ? 1 : b.compareTo(a));
        TreeMap<String, Integer> big = new TreeMap<>(nullsFirstRev);
        big.put(null, -1);
        for (int i = 0; i < 70; i++) big.put(String.format("s%02d", i), i);
        TreeMap<String, Integer> bigClone = (TreeMap<String, Integer>) big.clone();
        check(bigClone.size() == 71 && bigClone.firstKey() == null && "s00".equals(bigClone.lastKey()), "big clone");
        bigClone.remove(null);
        check(big.containsKey(null), "big clone independent");

        // Subclass clone (inherited and overridden super.clone()).
        SubTreeMap<Integer, String> sub = new SubTreeMap<>("t1", 7);
        sub.put(2, "b"); sub.put(1, "a");
        SubTreeMap<Integer, String> subC = (SubTreeMap<Integer, String>) sub.clone();
        check("t1".equals(subC.tag) && subC.count == 7 && toList(subC.keySet().iterator()).equals(Arrays.asList(1, 2)),
              "sub clone");
        SubTreeMapCloneOverride<Integer, String> ov = new SubTreeMapCloneOverride<>("t2", 9);
        ov.put(3, "c"); ov.put(1, "a");
        SubTreeMapCloneOverride<Integer, String> ovC = (SubTreeMapCloneOverride<Integer, String>) ov.clone();
        check("t2".equals(ovC.tag) && ovC.count == 9 && ovC.size() == 2, "sub cloneOv");

        // putAll, putIfAbsent, replace, remove(k,v), merge, compute*
        for (int n : new int[] { 5, 68 }) {
            TreeMap<Integer, Integer> m = new TreeMap<>();
            for (int i = 0; i < n; i++) m.put(i, i);
            TreeMap<Integer, Integer> dst = new TreeMap<>();
            dst.putAll(m);
            check(dst.equals(m) && dst.size() == n, "putAll " + n);
            check(dst.putIfAbsent(0, 99) == 0 && dst.get(0) == 0, "putIfAbsent hit " + n);
            check(dst.putIfAbsent(500, 50) == null && dst.get(500) == 50, "putIfAbsent miss " + n);
            check(dst.replace(500, 51) == 50 && dst.get(500) == 51, "replace2 " + n);
            check(!dst.replace(500, 99, 52) && dst.replace(500, 51, 52) && dst.get(500) == 52, "replace3 " + n);
            check(!dst.remove(500, 99) && dst.remove(500, 52) && !dst.containsKey(500), "remove2 " + n);
            check(dst.merge(0, 10, Integer::sum) == 10 && dst.merge(600, 7, Integer::sum) == 7, "merge " + n);
            check(dst.computeIfAbsent(601, k -> k * 2) == 1202, "computeIfAbsent " + n);
            check(dst.computeIfPresent(601, (k, v) -> v + 1) == 1203, "computeIfPresent " + n);
            check(dst.compute(601, (k, v) -> null) == null && !dst.containsKey(601), "compute remove " + n);
        }

        // ConcurrentSkipListMap & ConcurrentSkipListSet (MapMode::TREE + synchronized_ops).
        ConcurrentSkipListMap<Integer, String> cslm = new ConcurrentSkipListMap<>();
        for (int i = 69; i >= 0; i--) cslm.put(i, "v" + i);
        check(cslm.size() == 70 && cslm.firstKey() == 0 && cslm.lastKey() == 69, "cslm 70");
        boolean threw = false;
        try { cslm.put(null, "x"); } catch (NullPointerException e) { threw = true; }
        check(threw, "cslm null key NPE");
        threw = false;
        try { cslm.put(1, null); } catch (NullPointerException e) { threw = true; }
        check(threw, "cslm null val NPE");
        ConcurrentSkipListSet<Integer> csls = new ConcurrentSkipListSet<>();
        for (int i = 0; i < 10; i++) csls.add(i);
        check(csls.descendingIterator().next() == 9, "csls desc small");
    }

    private static void testGcStress() {
        List<TreeMap<String, String>> keep = new ArrayList<>();
        for (int i = 0; i < 32; i++) {
            TreeMap<String, String> m = new TreeMap<>();
            int cnt = (i % 4 == 0) ? 70 : 12;
            for (int j = cnt - 1; j >= 0; j--) {
                m.put(String.format("k_%02d_%03d", i, j), "v_" + i + "_" + j);
            }
            keep.add(m);
        }
        int checksum = 0;
        for (int r = 0; r < 6000; r++) {
            TreeMap<String, String> tmp = new TreeMap<>();
            int cnt = (r % 200 == 0) ? 68 : 6;
            for (int j = cnt - 1; j >= 0; j--) {
                tmp.put("t" + r + "_" + j, "v" + j);
            }
            tmp.remove("t" + r + "_2");
            for (Map.Entry<String, String> e : tmp.entrySet()) {
                checksum ^= e.getKey().length() + e.getValue().length();
            }
            if ((r & 3) == 0) {
                Set<SmallEnum> es = EnumSet.of(SmallEnum.values()[r % 5], SmallEnum.values()[(r + 2) % 5]);
                checksum += es.size();
            }
        }
        check(checksum != 0x12345679, "use checksum");
        for (int i = 0; i < 32; i++) {
            TreeMap<String, String> m = keep.get(i);
            int cnt = (i % 4 == 0) ? 70 : 12;
            check(m.size() == cnt, "gc survivor size " + i);
            int j = 0;
            for (Map.Entry<String, String> e : m.entrySet()) {
                check(String.format("k_%02d_%03d", i, j).equals(e.getKey()), "gc survivor key");
                check(("v_" + i + "_" + j).equals(e.getValue()), "gc survivor val");
                j++;
            }
        }
    }

    private static void testMultiChunkAndIterRemove() {
        // Cross multiple 128-node chunks, exercise two-child iterator remove, free-list reuse,
        // getOrDefault with present null values, navigable bounds, and descending iteration.
        TreeMap<Integer, String> tm = new TreeMap<>();
        for (int i = 0; i < 320; i++) {
            int k = (i * 197 + 13) % 320;
            tm.put(k, (k % 11 == 0) ? null : ("v" + k));
        }
        check(tm.size() == 320, "mc size 320");
        check(tm.getOrDefault(0, "DEF") == null && tm.containsKey(0), "mc null val god");
        check("DEF".equals(tm.getOrDefault(999, "DEF")), "mc miss god");
        check(Integer.valueOf(0).equals(tm.firstKey()) && Integer.valueOf(319).equals(tm.lastKey()), "mc ends");
        check(Integer.valueOf(159).equals(tm.lowerKey(160)) && Integer.valueOf(161).equals(tm.higherKey(160)), "mc lh");
        check(tm.lowerKey(0) == null && tm.higherKey(319) == null, "mc lh edge");

        // Remove every other key via keySet iterator (hits many two-child internal nodes)
        Iterator<Integer> it = tm.keySet().iterator();
        int expected = 0;
        while (it.hasNext()) {
            int k = it.next();
            check(k == expected, "mc iter order " + k + " vs " + expected);
            if ((k & 1) == 0) it.remove();
            expected++;
        }
        check(expected == 320 && tm.size() == 160, "mc post-iter-remove size");

        // Re-insert even keys (reuses free-list slots across chunks)
        for (int i = 0; i < 320; i += 2) {
            check(tm.put(i, "r" + i) == null, "mc reinsert " + i);
        }
        check(tm.size() == 320 && "r128".equals(tm.get(128)), "mc post-reinsert");

        // Descending iterator across promoted TreeSet > 256
        TreeSet<Integer> ts = new TreeSet<>(tm.keySet());
        Iterator<Integer> dit = ts.descendingIterator();
        int prev = 320;
        int cnt = 0;
        while (dit.hasNext()) {
            int v = dit.next();
            check(v == prev - 1, "mc desc " + v);
            prev = v;
            cnt++;
        }
        check(cnt == 320 && prev == 0, "mc desc count");

        // Drain via pollFirstEntry / pollLastEntry alternating
        int lo = 0, hi = 319;
        boolean front = true;
        while (!tm.isEmpty()) {
            Map.Entry<Integer, String> e = front ? tm.pollFirstEntry() : tm.pollLastEntry();
            check(e != null, "mc poll non-null");
            if (front) { check(e.getKey() == lo, "mc pollFirst " + lo); lo++; }
            else { check(e.getKey() == hi, "mc pollLast " + hi); hi--; }
            front = !front;
        }
        check(lo == hi + 1, "mc poll drained");

        // Custom null-allowing comparator across > 128 entries
        TreeMap<Integer, String> nt = new TreeMap<>(new Comparator<Integer>() {
            @Override public int compare(Integer a, Integer b) {
                if (a == b) return 0;
                if (a == null) return -1;
                if (b == null) return 1;
                return Integer.compare(a, b);
            }
        });
        nt.put(null, "NULL");
        for (int i = 1; i <= 200; i++) nt.put(i, "n" + i);
        check(nt.size() == 201 && "NULL".equals(nt.get(null)) && nt.firstKey() == null, "mc null cmp");
        check("NULL".equals(nt.remove(null)) && nt.size() == 200 && Integer.valueOf(1).equals(nt.firstKey()), "mc null rm");
    }

    public static void main(String[] args) {
        testEmptyAndNpe();
        testSizesAndPromotion();
        testComparatorNullsIdentityAndExceptions();
        testNavigableAndRange();
        testIteratorsCmeAndBadKey();
        testReentrantForEachAndReplaceAll();
        testEnumSet();
        testCloneAndMapOps();
        testMultiChunkAndIterRemove();
        testGcStress();
        System.out.println("TREE_MAP_COMPACT_OK");
    }
}
