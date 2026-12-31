import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.ConcurrentModificationException;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;

// Regression test for TreeMap/TreeSet Iterator.remove(), pollFirstEntry/pollLastEntry,
// descendingIterator().remove(), and LinkedHashMap.removeEldestEntry().
//
// In R8 8.6.2, RegisterMove.compareTo does `this.d - other.d` with NO_REGISTER = Integer.MIN_VALUE,
// producing a non-asymmetric 3-cycle (0 < 1 < MIN < 0). Iterator.remove() must unlink the
// last-returned entry directly rather than re-searching the tree by compareTo.
public final class TreeMapIterRemoveTest {
    private static final class BadKey implements Comparable<BadKey> {
        final int v;
        final int id;

        BadKey(int v, int id) {
            this.v = v;
            this.id = id;
        }

        @Override
        public int compareTo(BadKey other) {
            return this.v - other.v;
        }

        @Override
        public String toString() {
            return v + "#" + id;
        }
    }

    private static final class BoundedLru extends LinkedHashMap<String, Integer> {
        private final int maxEntries;

        BoundedLru(int maxEntries, boolean accessOrder) {
            super(16, 0.75f, accessOrder);
            this.maxEntries = maxEntries;
        }

        @Override
        protected boolean removeEldestEntry(Map.Entry<String, Integer> eldest) {
            return size() > maxEntries;
        }
    }

    private static void check(boolean cond, String msg) {
        if (!cond) {
            throw new AssertionError("FAIL: " + msg);
        }
    }

    private static void checkEq(Object actual, Object expected, String msg) {
        if (!String.valueOf(expected).equals(String.valueOf(actual))) {
            throw new AssertionError("FAIL: " + msg + " (expected=" + expected + ", actual=" + actual + ")");
        }
    }

    private static void swap(int[] a, int i, int j) {
        int tmp = a[i];
        a[i] = a[j];
        a[j] = tmp;
    }

    private static void permute(int[] a, int start, List<int[]> out) {
        if (start == a.length) {
            out.add(Arrays.copyOf(a, a.length));
            return;
        }
        for (int i = start; i < a.length; i++) {
            swap(a, start, i);
            permute(a, start + 1, out);
            swap(a, start, i);
        }
    }

    private static int drainAllViews(int[] perm) {
        int stuck = 0;

        // 1. TreeSet.iterator()
        TreeSet<BadKey> ts = new TreeSet<>();
        for (int i = 0; i < perm.length; i++) {
            ts.add(new BadKey(perm[i], i));
        }
        int init = ts.size();
        int removed = 0;
        Iterator<BadKey> tsIt = ts.iterator();
        while (tsIt.hasNext() && removed <= init) {
            tsIt.next();
            tsIt.remove();
            removed++;
        }
        if (!ts.isEmpty() || removed != init) {
            System.err.println("STUCK TreeSet.iterator: " + Arrays.toString(perm) + " rem=" + ts.size());
            stuck++;
        }

        // 2. TreeSet.iterator() (repeated passes, mimicking RegisterMoveScheduler.schedule())
        TreeSet<BadKey> tsLoop = new TreeSet<>();
        for (int i = 0; i < perm.length; i++) {
            tsLoop.add(new BadKey(perm[i], i));
        }
        int passes = 0;
        while (!tsLoop.isEmpty() && passes < perm.length + 2) {
            Iterator<BadKey> it = tsLoop.iterator();
            while (it.hasNext()) {
                it.next();
                it.remove();
                break;
            }
            passes++;
        }
        if (!tsLoop.isEmpty()) {
            System.err.println("STUCK TreeSet pass-loop: " + Arrays.toString(perm) + " rem=" + tsLoop.size());
            stuck++;
        }

        // 3. TreeSet.descendingIterator()
        TreeSet<BadKey> tsDesc = new TreeSet<>();
        for (int i = 0; i < perm.length; i++) {
            tsDesc.add(new BadKey(perm[i], i));
        }
        int descInit = tsDesc.size();
        int descRem = 0;
        Iterator<BadKey> descIt = tsDesc.descendingIterator();
        while (descIt.hasNext() && descRem <= descInit) {
            descIt.next();
            descIt.remove();
            descRem++;
        }
        if (!tsDesc.isEmpty() || descRem != descInit) {
            System.err.println("STUCK TreeSet.descendingIterator: " + Arrays.toString(perm) + " rem=" + tsDesc.size());
            stuck++;
        }

        // 4. TreeMap.entrySet().iterator()
        TreeMap<BadKey, Integer> tmE = new TreeMap<>();
        for (int i = 0; i < perm.length; i++) {
            tmE.put(new BadKey(perm[i], i), i);
        }
        int eInit = tmE.size();
        int eRem = 0;
        Iterator<Map.Entry<BadKey, Integer>> eIt = tmE.entrySet().iterator();
        while (eIt.hasNext() && eRem <= eInit) {
            eIt.next();
            eIt.remove();
            eRem++;
        }
        if (!tmE.isEmpty() || eRem != eInit) {
            System.err.println("STUCK TreeMap.entrySet: " + Arrays.toString(perm) + " rem=" + tmE.size());
            stuck++;
        }

        // 5. TreeMap.keySet().iterator()
        TreeMap<BadKey, Integer> tmK = new TreeMap<>();
        for (int i = 0; i < perm.length; i++) {
            tmK.put(new BadKey(perm[i], i), i);
        }
        int kInit = tmK.size();
        int kRem = 0;
        Iterator<BadKey> kIt = tmK.keySet().iterator();
        while (kIt.hasNext() && kRem <= kInit) {
            kIt.next();
            kIt.remove();
            kRem++;
        }
        if (!tmK.isEmpty() || kRem != kInit) {
            System.err.println("STUCK TreeMap.keySet: " + Arrays.toString(perm) + " rem=" + tmK.size());
            stuck++;
        }

        // 6. TreeMap.values().iterator()
        TreeMap<BadKey, Integer> tmV = new TreeMap<>();
        for (int i = 0; i < perm.length; i++) {
            tmV.put(new BadKey(perm[i], i), i);
        }
        int vInit = tmV.size();
        int vRem = 0;
        Iterator<Integer> vIt = tmV.values().iterator();
        while (vIt.hasNext() && vRem <= vInit) {
            vIt.next();
            vIt.remove();
            vRem++;
        }
        if (!tmV.isEmpty() || vRem != vInit) {
            System.err.println("STUCK TreeMap.values: " + Arrays.toString(perm) + " rem=" + tmV.size());
            stuck++;
        }

        // 7. TreeMap.pollFirstEntry() & TreeSet.pollFirst()
        TreeMap<BadKey, Integer> tmPF = new TreeMap<>();
        TreeSet<BadKey> tsPF = new TreeSet<>();
        for (int i = 0; i < perm.length; i++) {
            BadKey k = new BadKey(perm[i], i);
            tmPF.put(k, i);
            tsPF.add(k);
        }
        int pfInit = tmPF.size();
        int pfRem = 0;
        while (tmPF.pollFirstEntry() != null && pfRem <= pfInit) {
            pfRem++;
        }
        if (!tmPF.isEmpty() || pfRem != pfInit) {
            System.err.println("STUCK TreeMap.pollFirstEntry: " + Arrays.toString(perm) + " rem=" + tmPF.size());
            stuck++;
        }
        int tspfInit = tsPF.size();
        int tspfRem = 0;
        while (tsPF.pollFirst() != null && tspfRem <= tspfInit) {
            tspfRem++;
        }
        if (!tsPF.isEmpty() || tspfRem != tspfInit) {
            System.err.println("STUCK TreeSet.pollFirst: " + Arrays.toString(perm) + " rem=" + tsPF.size());
            stuck++;
        }

        // 8. TreeMap.pollLastEntry() & TreeSet.pollLast()
        TreeMap<BadKey, Integer> tmPL = new TreeMap<>();
        TreeSet<BadKey> tsPL = new TreeSet<>();
        for (int i = 0; i < perm.length; i++) {
            BadKey k = new BadKey(perm[i], i);
            tmPL.put(k, i);
            tsPL.add(k);
        }
        int plInit = tmPL.size();
        int plRem = 0;
        while (tmPL.pollLastEntry() != null && plRem <= plInit) {
            plRem++;
        }
        if (!tmPL.isEmpty() || plRem != plInit) {
            System.err.println("STUCK TreeMap.pollLastEntry: " + Arrays.toString(perm) + " rem=" + tmPL.size());
            stuck++;
        }
        int tsplInit = tsPL.size();
        int tsplRem = 0;
        while (tsPL.pollLast() != null && tsplRem <= tsplInit) {
            tsplRem++;
        }
        if (!tsPL.isEmpty() || tsplRem != tsplInit) {
            System.err.println("STUCK TreeSet.pollLast: " + Arrays.toString(perm) + " rem=" + tsPL.size());
            stuck++;
        }

        return stuck;
    }

    private static void testOverflowPermutations() {
        List<int[]> perms = new ArrayList<>();
        permute(new int[]{Integer.MIN_VALUE, 0, 1, 2, 3}, 0, perms);
        permute(new int[]{Integer.MIN_VALUE, Integer.MIN_VALUE, 0, 1, 2}, 0, perms);
        checkEq(perms.size(), 240, "permutation count");

        int stuckPerms = 0;
        for (int[] perm : perms) {
            if (drainAllViews(perm) != 0) {
                stuckPerms++;
            }
        }
        checkEq(stuckPerms, 0, "stuck permutations out of 240");

        // Extra signed-overflow boundary permutations (catches libstdc++ emplace_hint RB-tree
        // left-subtree overwrite when cmp(p, k) < 0 && cmp(k, p) < 0)
        List<int[]> extra = new ArrayList<>();
        permute(new int[]{Integer.MIN_VALUE, -1, 0, 1, Integer.MAX_VALUE}, 0, extra);
        permute(new int[]{Integer.MIN_VALUE, Integer.MIN_VALUE, 0, 1, Integer.MAX_VALUE}, 0, extra);
        int extraStuck = 0;
        for (int[] perm : extra) {
            if (drainAllViews(perm) != 0) {
                extraStuck++;
            }
        }
        checkEq(extraStuck, 0, "stuck extra boundary permutations out of 240");

        // Synchronized TreeSet with overflowing comparator (snapshot-backed iterator)
        Set<BadKey> sync = Collections.synchronizedSet(new TreeSet<BadKey>());
        int[] worst = new int[]{Integer.MIN_VALUE, 1, 0, 2, 3};
        for (int i = 0; i < worst.length; i++) {
            sync.add(new BadKey(worst[i], i));
        }
        synchronized (sync) {
            int init = sync.size();
            int rem = 0;
            Iterator<BadKey> it = sync.iterator();
            while (it.hasNext() && rem <= init) {
                it.next();
                it.remove();
                rem++;
            }
            check(sync.isEmpty() && rem == init, "synchronized TreeSet drain");
        }

        // Empty poll returns null
        TreeMap<BadKey, Integer> emptyMap = new TreeMap<>();
        check(emptyMap.pollFirstEntry() == null, "empty pollFirstEntry");
        check(emptyMap.pollLastEntry() == null, "empty pollLastEntry");
        TreeSet<BadKey> emptySet = new TreeSet<>();
        check(emptySet.pollFirst() == null, "empty pollFirst");
        check(emptySet.pollLast() == null, "empty pollLast");
    }

    private static void testRemoveEldestEntry() {
        BoundedLru fifo = new BoundedLru(3, false);
        fifo.put("a", 1);
        fifo.put("b", 2);
        fifo.put("c", 3);
        fifo.put("d", 4);
        checkEq(fifo.keySet().toString(), "[b, c, d]", "insertion-order removeEldestEntry");

        BoundedLru lru = new BoundedLru(3, true);
        lru.put("a", 1);
        lru.put("b", 2);
        lru.put("c", 3);
        lru.get("a"); // 'b' is now eldest
        lru.put("d", 4);
        checkEq(lru.keySet().toString(), "[c, a, d]", "access-order removeEldestEntry");
        lru.put("c", 30); // update existing key does not evict
        checkEq(lru.size(), 3, "LRU update keeps size");
    }

    private static void testIteratorContracts() {
        // remove() before next() throws ISE
        TreeMap<String, Integer> m1 = new TreeMap<>();
        m1.put("a", 1);
        Iterator<String> it1 = m1.keySet().iterator();
        boolean iseBefore = false;
        try {
            it1.remove();
        } catch (IllegalStateException expected) {
            iseBefore = true;
        }
        check(iseBefore, "remove() before next() throws ISE");
        checkEq(m1.size(), 1, "map intact after ISE before next");

        // Double remove() throws ISE
        it1.next();
        it1.remove();
        boolean iseDouble = false;
        try {
            it1.remove();
        } catch (IllegalStateException expected) {
            iseDouble = true;
        }
        check(iseDouble, "double remove() throws ISE");
        checkEq(m1.size(), 0, "map empty after single remove");

        // TreeMap concurrent modification before remove() throws CME
        TreeMap<String, Integer> m2 = new TreeMap<>();
        m2.put("a", 1);
        m2.put("b", 2);
        Iterator<Map.Entry<String, Integer>> it2 = m2.entrySet().iterator();
        it2.next();
        m2.put("c", 3);
        boolean cmeTree = false;
        try {
            it2.remove();
        } catch (ConcurrentModificationException expected) {
            cmeTree = true;
        }
        check(cmeTree, "TreeMap CME before remove()");
        checkEq(m2.size(), 3, "TreeMap intact after CME");

        // LinkedHashMap concurrent modification before remove() throws CME
        LinkedHashMap<String, Integer> m3 = new LinkedHashMap<>();
        m3.put("a", 1);
        m3.put("b", 2);
        Iterator<String> it3 = m3.keySet().iterator();
        it3.next();
        m3.put("c", 3);
        boolean cmeLinked = false;
        try {
            it3.remove();
        } catch (ConcurrentModificationException expected) {
            cmeLinked = true;
        }
        check(cmeLinked, "LinkedHashMap CME before remove()");
        checkEq(m3.size(), 3, "LinkedHashMap intact after CME");

        // Partial remove leaves remaining keys searchable and ordered
        TreeMap<String, Integer> m4 = new TreeMap<>();
        m4.put("a", 1);
        m4.put("b", 2);
        m4.put("c", 3);
        m4.put("d", 4);
        Iterator<Map.Entry<String, Integer>> it4 = m4.entrySet().iterator();
        while (it4.hasNext()) {
            String k = it4.next().getKey();
            if (k.equals("b") || k.equals("d")) {
                it4.remove();
            }
        }
        checkEq(m4.keySet().toString(), "[a, c]", "partial TreeMap remove");
        checkEq(m4.get("b"), null, "removed key absent");
        checkEq(m4.get("c"), 3, "kept key still searchable");

        // Unmodifiable set/map iterator.remove() throws UOE
        Set<String> unmod = Collections.unmodifiableSet(m4.keySet());
        Iterator<String> it5 = unmod.iterator();
        it5.next();
        boolean uoe = false;
        try {
            it5.remove();
        } catch (UnsupportedOperationException expected) {
            uoe = true;
        }
        check(uoe, "unmodifiableSet iterator.remove() throws UOE");
        checkEq(m4.size(), 2, "unmodifiableSet backing intact");
    }

    public static void main(String[] argv) {
        testOverflowPermutations();
        testRemoveEldestEntry();
        testIteratorContracts();
        System.out.println("TREEMAP_ITER_REMOVE_OK");
    }
}
