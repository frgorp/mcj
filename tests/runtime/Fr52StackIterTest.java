import java.util.AbstractList;
import java.util.AbstractMap;
import java.util.AbstractSet;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.ConcurrentModificationException;
import java.util.HashMap;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.LinkedList;
import java.util.List;
import java.util.ListIterator;
import java.util.Map;
import java.util.NoSuchElementException;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.Vector;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.CopyOnWriteArraySet;

public class Fr52StackIterTest {
    private static volatile Iterator<?> escapedIter;
    private static volatile Object sinkObj;
    private static volatile long clobberSink;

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

    private static void expectCme(Runnable r, String msg) {
        try {
            r.run();
        } catch (ConcurrentModificationException expected) {
            return;
        }
        throw new AssertionError("FAIL (expected CME): " + msg);
    }

    private static void expectIoobe(Runnable r, String msg) {
        try {
            r.run();
        } catch (IndexOutOfBoundsException expected) {
            return;
        }
        throw new AssertionError("FAIL (expected IOOBE): " + msg);
    }

    private static void expectNsee(Runnable r, String msg) {
        try {
            r.run();
        } catch (NoSuchElementException expected) {
            return;
        }
        throw new AssertionError("FAIL (expected NSEE): " + msg);
    }

    private static void expectUoe(Runnable r, String msg) {
        try {
            r.run();
        } catch (UnsupportedOperationException expected) {
            return;
        }
        throw new AssertionError("FAIL (expected UOE): " + msg);
    }

    private static long clobberStack(int depth) {
        long a = 0x1122334455667788L ^ depth;
        long b = 0x2233445566778899L * (depth + 1);
        long c = 0x33445566778899AAL + depth;
        long d = 0x445566778899AABBL - depth;
        long e = a ^ b ^ c ^ d;
        if (depth <= 0) {
            clobberSink = e;
            return e;
        }
        return e ^ clobberStack(depth - 1);
    }

    // Custom Iterable whose Iterator saves `this` to a static field during next().
    static final class CapturingIter implements Iterator<String> {
        private final String[] items;
        private int idx;

        CapturingIter(String[] items) {
            this.items = items;
        }

        @Override
        public boolean hasNext() {
            return idx < items.length;
        }

        @Override
        public String next() {
            if (idx >= items.length) throw new NoSuchElementException();
            escapedIter = this;
            return items[idx++];
        }
    }

    static final class CapturingIterable implements Iterable<String> {
        private final String[] items;

        CapturingIterable(String[] items) {
            this.items = items;
        }

        @Override
        public Iterator<String> iterator() {
            return new CapturingIter(items);
        }
    }

    static final class CustomHashMap extends HashMap<String, Integer> {
        int keySetCalls;
        int entrySetCalls;
        int valuesCalls;

        @Override
        public Set<String> keySet() {
            keySetCalls++;
            return new LinkedHashSet<>(Arrays.asList("ck1", "ck2"));
        }

        @Override
        public Set<Map.Entry<String, Integer>> entrySet() {
            entrySetCalls++;
            Set<Map.Entry<String, Integer>> out = new LinkedHashSet<>();
            out.add(new AbstractMap.SimpleEntry<>("ce", 42));
            return out;
        }

        @Override
        public Collection<Integer> values() {
            valuesCalls++;
            return Arrays.asList(10, 20, 30);
        }
    }

    static final class CustomAbstractMap extends AbstractMap<String, String> {
        private final List<Map.Entry<String, String>> entries = Arrays.<Map.Entry<String, String>>asList(
                new SimpleImmutableEntry<>("a", "1"),
                new SimpleImmutableEntry<>("b", "2"));

        @Override
        public Set<Map.Entry<String, String>> entrySet() {
            return new AbstractSet<Map.Entry<String, String>>() {
                @Override
                public Iterator<Map.Entry<String, String>> iterator() {
                    return entries.iterator();
                }

                @Override
                public int size() {
                    return entries.size();
                }
            };
        }
    }

    static final class NullViewMap extends HashMap<String, String> {
        @Override
        public Set<String> keySet() {
            return null;
        }
    }

    static final class CustomArrayList extends ArrayList<String> {
        int li0Calls;
        int li1Calls;

        @Override
        public ListIterator<String> listIterator() {
            li0Calls++;
            return new ArrayList<>(Arrays.asList("x0", "x1")).listIterator();
        }

        @Override
        public ListIterator<String> listIterator(int index) {
            li1Calls++;
            return new ArrayList<>(Arrays.asList("y0", "y1", "y2")).listIterator(index);
        }
    }

    static final class CustomAbstractList extends AbstractList<String> {
        private final String[] arr = new String[] { "p", "q", "r" };

        @Override
        public String get(int index) {
            return arr[index];
        }

        @Override
        public int size() {
            return arr.length;
        }
    }

    private static long sumList(List<String> list) {
        long s = 0;
        for (String v : list) {
            s += v.length();
        }
        return s;
    }

    private static long sumIterable(Iterable<String> it) {
        long s = 0;
        for (String v : it) {
            s += v.length();
        }
        return s;
    }

    private static long sumMapKeys(Map<String, Integer> map) {
        long s = 0;
        for (String k : map.keySet()) {
            s += k.length();
        }
        return s;
    }

    private static long sumMapValues(Map<String, Integer> map) {
        long s = 0;
        for (Integer v : map.values()) {
            s += v;
        }
        return s;
    }

    private static long sumMapEntries(Map<String, Integer> map) {
        long s = 0;
        for (Map.Entry<String, Integer> e : map.entrySet()) {
            s += e.getKey().length() * 100L + e.getValue();
        }
        return s;
    }

    private static long walkListIter0(List<String> list) {
        long s = 0;
        ListIterator<String> li = list.listIterator();
        while (li.hasNext()) {
            s += li.nextIndex() * 10L + li.next().length();
        }
        while (li.hasPrevious()) {
            s += li.previousIndex() * 3L + li.previous().length();
        }
        return s;
    }

    private static long walkListIterIdx(List<String> list, int idx) {
        long s = 0;
        ListIterator<String> li = list.listIterator(idx);
        while (li.hasPrevious()) {
            s = s * 31L + li.previous().length();
        }
        while (li.hasNext()) {
            s = s * 17L + li.next().length();
        }
        return s;
    }

    private static Iterator<String> escapeReturnedIter(List<String> list) {
        return list.iterator();
    }

    private static Iterator<String> escapeReturnedMapKeyIter(Map<String, Integer> map) {
        return map.keySet().iterator();
    }

    private static void escapeFieldIter(List<String> list) {
        escapedIter = list.iterator();
    }

    private static long escapeLoopCarried(List<String> list) {
        Iterator<String> prev = null;
        long total = 0;
        for (int i = 0; i < 3; i++) {
            Iterator<String> cur = list.iterator();
            if (prev != null && prev.hasNext()) {
                total += prev.next().length();
            }
            if (cur.hasNext()) {
                total += cur.next().length();
            }
            prev = cur;
        }
        if (prev != null && prev.hasNext()) {
            total += prev.next().length();
        }
        return total;
    }

    private static long escapeLoopCarriedFusedMap(Map<String, Integer> map) {
        Iterator<String> prev = null;
        long total = 0;
        for (int i = 0; i < 3; i++) {
            Iterator<String> cur = map.keySet().iterator();
            if (prev != null && prev.hasNext()) {
                total += prev.next().length();
            }
            if (cur.hasNext()) {
                total += cur.next().length();
            }
            prev = cur;
        }
        return total;
    }

    private static void runCapturingIterable() {
        CapturingIterable ci = new CapturingIterable(new String[] { "alpha", "beta", "gamma" });
        for (String s : ci) {
            if ("alpha".equals(s)) {
                return;
            }
        }
    }

    private static long gcMidIteration() {
        Iterator<String> it;
        {
            List<String> tmp = new ArrayList<>();
            for (int i = 0; i < 32; i++) {
                tmp.add("item-" + i);
            }
            it = tmp.iterator();
        }
        long sum = 0;
        int seen = 0;
        while (it.hasNext()) {
            if (seen == 10 || seen == 25) {
                for (int g = 0; g < 4000; g++) {
                    sinkObj = new byte[256];
                }
                System.gc();
            }
            String s = it.next();
            check(("item-" + seen).equals(s), "gc mid-iter elem " + seen + ": " + s);
            sum += s.length();
            seen++;
        }
        check(seen == 32, "gc mid-iter count");
        return sum;
    }

    private static long gcMidMapIteration() {
        Iterator<Map.Entry<String, Integer>> it;
        {
            Map<String, Integer> tmp = new LinkedHashMap<>();
            for (int i = 0; i < 24; i++) {
                tmp.put("k" + i, i + 1);
            }
            it = tmp.entrySet().iterator();
        }
        long sum = 0;
        int seen = 0;
        while (it.hasNext()) {
            if (seen == 8) {
                for (int g = 0; g < 4000; g++) {
                    sinkObj = new byte[256];
                }
                System.gc();
            }
            Map.Entry<String, Integer> e = it.next();
            check(("k" + seen).equals(e.getKey()), "gc map key " + seen);
            sum += e.getValue();
            seen++;
        }
        check(seen == 24, "gc map count");
        return sum;
    }

    private static long nestedSameCollection(List<Integer> list, Map<String, Integer> map) {
        long s = 0;
        for (Integer a : list) {
            for (Integer b : list) {
                s += a * b;
            }
        }
        for (String k1 : map.keySet()) {
            for (String k2 : map.keySet()) {
                s += k1.length() + k2.length();
            }
        }
        return s;
    }

    private static long fusedInTryCatch(Map<String, Integer> map) {
        long s = 0;
        try {
            for (String k : map.keySet()) {
                s += k.length();
            }
            for (Integer v : map.values()) {
                s += v;
            }
        } catch (NullPointerException e) {
            return -1;
        }
        return s;
    }

    private static long liveLocalAcrossFusedIter(List<String> list, Map<String, Integer> map) {
        // Ensures backward local liveness skips the fused iterator() pc properly so `outer`
        // stays live across `map.keySet().iterator()`.
        Iterator<String> outer = list.iterator();
        long s = 0;
        while (outer.hasNext()) {
            String item = outer.next();
            for (String k : map.keySet()) {
                s += item.length() + k.length();
            }
        }
        return s;
    }

    private static long testBuiltins() {
        List<String> al = new ArrayList<>(Arrays.asList("a", "bb", "ccc"));
        List<String> ll = new LinkedList<>(al);
        ArrayDeque<String> ad = new ArrayDeque<>(al);
        Set<String> hs = new HashSet<>(al);
        Set<String> lhs = new LinkedHashSet<>(al);
        Set<String> ts = new TreeSet<>(al);
        List<String> sl = Collections.singletonList("hello");
        List<String> sub = new ArrayList<>(Arrays.asList("z", "a", "bb", "ccc", "w")).subList(1, 4);
        List<String> syncL = Collections.synchronizedList(new ArrayList<>(al));
        List<String> cowL = new CopyOnWriteArrayList<>(al);
        Set<String> cowS = new CopyOnWriteArraySet<>(al);
        Vector<String> vec = new Vector<>(al);
        List<String> of1 = List.of("solo");
        List<String> of3 = List.of("x", "yy", "zzz");

        check(sumList(al) == 6, "ArrayList");
        check(sumList(ll) == 6, "LinkedList");
        check(sumIterable(ad) == 6, "ArrayDeque");
        check(sumIterable(hs) == 6, "HashSet");
        check(sumIterable(lhs) == 6, "LinkedHashSet");
        check(sumIterable(ts) == 6, "TreeSet");
        check(sumList(sl) == 5, "singletonList");
        check(sumList(sub) == 6, "subList");
        check(sumList(syncL) == 6, "synchronizedList");
        check(sumList(cowL) == 6, "CopyOnWriteArrayList");
        check(sumIterable(cowS) == 6, "CopyOnWriteArraySet");
        check(sumList(vec) == 6, "Vector");
        check(sumList(of1) == 4, "List.of(1)");
        check(sumList(of3) == 6, "List.of(3)");

        // Separate view + iterator (tests rt_Iterable_iterator_stack on map views)
        Map<String, Integer> ihm = new IdentityHashMap<>();
        ihm.put(new String("k"), 1);
        ihm.put(new String("k"), 2);
        Set<String> ihmKeys = ihm.keySet();
        Collection<Integer> ihmVals = ihm.values();
        Set<Map.Entry<String, Integer>> ihmEntries = ihm.entrySet();
        check(sumIterable(ihmKeys) == 2, "IHM keySet iter");
        int iv = 0;
        for (Integer x : ihmVals) iv += x;
        check(iv == 3, "IHM values iter");
        int ie = 0;
        for (Map.Entry<String, Integer> e : ihmEntries) ie += e.getKey().length() + e.getValue();
        check(ie == 5, "IHM entrySet iter");

        // Fused map views: HashMap, LinkedHashMap, IdentityHashMap, small TreeMap, large TreeMap
        Map<String, Integer> hm = new HashMap<>();
        hm.put("a", 1);
        hm.put("bb", 2);
        Map<String, Integer> lhm = new LinkedHashMap<>();
        lhm.put("a", 1);
        lhm.put("bb", 2);
        Map<String, Integer> tmSmall = new TreeMap<>();
        tmSmall.put("a", 1);
        tmSmall.put("bb", 2);
        Map<String, Integer> tmLarge = new TreeMap<>();
        long expectedLargeVals = 0;
        long expectedLargeKeys = 0;
        for (int i = 0; i < 64; i++) {
            String k = "key" + (i < 10 ? "0" + i : "" + i);
            tmLarge.put(k, i);
            expectedLargeVals += i;
            expectedLargeKeys += k.length();
        }
        check(sumMapKeys(hm) == 3 && sumMapValues(hm) == 3 && sumMapEntries(hm) == 303, "HashMap");
        check(sumMapKeys(lhm) == 3 && sumMapValues(lhm) == 3 && sumMapEntries(lhm) == 303, "LinkedHashMap");
        check(sumMapKeys(ihm) == 2 && sumMapValues(ihm) == 3 && sumMapEntries(ihm) == 203, "IdentityHashMap fused");
        check(sumMapKeys(tmSmall) == 3 && sumMapValues(tmSmall) == 3 && sumMapEntries(tmSmall) == 303, "TreeMap small");
        check(sumMapKeys(tmLarge) == expectedLargeKeys && sumMapValues(tmLarge) == expectedLargeVals
                && sumMapEntries(tmLarge) == expectedLargeKeys * 100L + expectedLargeVals, "TreeMap large");

        // TreeMap large ordering preserved
        String prevKey = null;
        int largeCount = 0;
        for (String k : tmLarge.keySet()) {
            if (prevKey != null) check(prevKey.compareTo(k) < 0, "TreeMap large order");
            prevKey = k;
            largeCount++;
        }
        check(largeCount == 64, "TreeMap large count");

        // EmptyMap views
        Map<String, Integer> em = Collections.emptyMap();
        check((Object) em.keySet() == (Object) Collections.emptySet(), "emptyMap.keySet singleton");
        check((Object) em.entrySet() == (Object) Collections.emptySet(), "emptyMap.entrySet singleton");
        check(sumMapKeys(em) == 0 && sumMapValues(em) == 0 && sumMapEntries(em) == 0, "emptyMap fused");

        // Unmodifiable / synchronized / concurrent maps
        Map<String, Integer> um = Collections.unmodifiableMap(hm);
        check(sumMapKeys(um) == 3 && sumMapValues(um) == 3 && sumMapEntries(um) == 303, "unmodifiableMap");
        expectUoe(() -> {
            Iterator<String> it = um.keySet().iterator();
            it.next();
            it.remove();
        }, "unmodifiableMap keySet iter remove");
        expectUoe(() -> {
            Iterator<Integer> it = um.values().iterator();
            it.next();
            it.remove();
        }, "unmodifiableMap values iter remove");
        expectUoe(() -> {
            Iterator<Map.Entry<String, Integer>> it = um.entrySet().iterator();
            it.next();
            it.remove();
        }, "unmodifiableMap entrySet iter remove");

        Map<String, Integer> sm = Collections.synchronizedMap(new HashMap<>(hm));
        check(sumMapKeys(sm) == 3 && sumMapValues(sm) == 3 && sumMapEntries(sm) == 303, "synchronizedMap");

        Map<String, Integer> chm = new ConcurrentHashMap<>(hm);
        check(sumMapKeys(chm) == 3 && sumMapValues(chm) == 3 && sumMapEntries(chm) == 303, "ConcurrentHashMap");

        // CopyOnWriteArrayList snapshot isolation during iteration
        List<String> cowMut = new CopyOnWriteArrayList<>(Arrays.asList("a", "b"));
        StringBuilder cowSeen = new StringBuilder();
        for (String s : cowMut) {
            cowSeen.append(s);
            if ("a".equals(s)) cowMut.add("c");
        }
        check("ab".equals(cowSeen.toString()), "COW snapshot: " + cowSeen);
        check(cowMut.size() == 3, "COW size after add");

        // CopyOnWriteArraySet snapshot isolation during iteration
        Set<String> cowSetMut = new CopyOnWriteArraySet<>(Arrays.asList("a", "b"));
        int cowSetSeen = 0;
        for (String s : cowSetMut) {
            cowSetSeen++;
            if ("a".equals(s)) cowSetMut.add("c");
        }
        check(cowSetSeen == 2, "COWSet snapshot: " + cowSetSeen);

        return expectedLargeVals;
    }

    private static void testListIterator() {
        List<String> al = new ArrayList<>(Arrays.asList("a", "bb", "ccc"));
        check(walkListIter0(al) == (0 + 1 + 10 + 2 + 20 + 3) + (6 + 3 + 3 + 2 + 0 + 1), "listIter0 ArrayList");
        long idx1 = walkListIterIdx(al, 1);
        check(idx1 == (((1L * 17L + 1L) * 17L + 2L) * 17L + 3L), "listIterIdx ArrayList: " + idx1);
        check(walkListIterIdx(al, 3) > 0, "listIterIdx end");

        // set / add / remove
        List<String> mut = new ArrayList<>(Arrays.asList("one", "two", "three"));
        ListIterator<String> li = mut.listIterator();
        check(li.nextIndex() == 0 && li.previousIndex() == -1 && !li.hasPrevious(), "li start");
        check("one".equals(li.next()), "li next 0");
        li.set("ONE");
        li.add("inserted");
        check("two".equals(li.next()), "li next 1");
        li.remove();
        check(li.hasPrevious() && "inserted".equals(li.previous()), "li prev");
        check(Arrays.asList("ONE", "inserted", "three").equals(mut), "li mutated: " + mut);

        // singletonList listIterator(0/1)
        List<String> sl = Collections.singletonList("only");
        ListIterator<String> sli0 = sl.listIterator(0);
        check(sli0.hasNext() && !sli0.hasPrevious() && sli0.nextIndex() == 0 && sli0.previousIndex() == -1, "sli0");
        check("only".equals(sli0.next()), "sli0 next");
        check(!sli0.hasNext() && sli0.hasPrevious() && sli0.nextIndex() == 1 && sli0.previousIndex() == 0, "sli0 after");
        expectNsee(() -> sli0.next(), "sli0 next at end");
        ListIterator<String> sli1 = sl.listIterator(1);
        check(!sli1.hasNext() && sli1.hasPrevious(), "sli1");
        check("only".equals(sli1.previous()), "sli1 prev");
        expectUoe(() -> {
            ListIterator<String> sliR = sl.listIterator();
            sliR.next();
            sliR.remove();
        }, "sli remove");
        expectUoe(() -> sl.listIterator().add("x"), "sli add");
        expectIoobe(() -> sl.listIterator(-1), "sli -1");
        expectIoobe(() -> sl.listIterator(2), "sli 2");

        // IOOBE on ArrayList and emptyList
        expectIoobe(() -> al.listIterator(-1), "al -1");
        expectIoobe(() -> al.listIterator(4), "al 4");
        List<String> emptyL = Collections.emptyList();
        check(!emptyL.listIterator(0).hasNext() && !emptyL.listIterator(0).hasPrevious(), "emptyL li(0)");
        expectIoobe(() -> emptyL.listIterator(1), "emptyL 1");

        // subList listIterator
        List<String> base = new ArrayList<>(Arrays.asList("0", "1", "2", "3"));
        List<String> sub = base.subList(1, 3);
        ListIterator<String> subLi = sub.listIterator(1);
        check("2".equals(subLi.next()) && !subLi.hasNext(), "subLi next");
        check("2".equals(subLi.previous()) && "1".equals(subLi.previous()), "subLi prev");
        expectIoobe(() -> sub.listIterator(3), "subLi 3");

        // sync / COW listIterator
        List<String> syncL = Collections.synchronizedList(new ArrayList<>(al));
        check(walkListIter0(syncL) == walkListIter0(al), "syncL li");
        List<String> cowL = new CopyOnWriteArrayList<>(al);
        check(walkListIter0(cowL) == walkListIter0(al), "cowL li");
    }

    private static void testSubclassesAndNulls() {
        // Custom Iterable / Iterator whose next() escapes `this`
        escapedIter = null;
        runCapturingIterable();
        clobberStack(64);
        check(escapedIter != null, "capturing iter escaped");
        check(escapedIter.hasNext() && "beta".equals(escapedIter.next()), "capturing iter beta");
        check(escapedIter.hasNext() && "gamma".equals(escapedIter.next()), "capturing iter gamma");
        check(!escapedIter.hasNext(), "capturing iter done");
        escapedIter = null;

        // Custom HashMap subclass overriding keySet/entrySet/values
        CustomHashMap chm = new CustomHashMap();
        chm.put("real", 1);
        Map<String, Integer> asMap = chm;
        check(sumMapKeys(asMap) == 6 && chm.keySetCalls == 1, "CustomHashMap keySet");
        check(sumMapEntries(asMap) == 242 && chm.entrySetCalls == 1, "CustomHashMap entrySet");
        check(sumMapValues(asMap) == 60 && chm.valuesCalls == 1, "CustomHashMap values");

        // Custom AbstractMap subclass
        Map<String, String> cam = new CustomAbstractMap();
        StringBuilder sb = new StringBuilder();
        for (Map.Entry<String, String> e : cam.entrySet()) {
            sb.append(e.getKey()).append(e.getValue());
        }
        check("a1b2".equals(sb.toString()), "CustomAbstractMap entrySet: " + sb);
        StringBuilder sbk = new StringBuilder();
        for (String k : cam.keySet()) sbk.append(k);
        check("ab".equals(sbk.toString()), "CustomAbstractMap keySet: " + sbk);

        // User Map whose keySet() returns null -> NPE
        Map<String, String> nvm = new NullViewMap();
        expectNpe(() -> {
            for (String k : nvm.keySet()) {
                sinkObj = k;
            }
        }, "NullViewMap keySet().iterator()");

        // Custom ArrayList subclass overriding listIterator() and listIterator(int)
        CustomArrayList cal = new CustomArrayList();
        cal.add("orig");
        List<String> asList = cal;
        ListIterator<String> li0 = asList.listIterator();
        check(cal.li0Calls == 1 && "x0".equals(li0.next()) && "x1".equals(li0.next()), "CustomArrayList li0");
        ListIterator<String> li1 = asList.listIterator(1);
        check(cal.li1Calls == 1 && "y1".equals(li1.next()) && "y2".equals(li1.next()), "CustomArrayList li1");

        // Custom AbstractList subclass
        List<String> absl = new CustomAbstractList();
        ListIterator<String> ali = absl.listIterator(1);
        check("q".equals(ali.next()) && "r".equals(ali.next()) && !ali.hasNext(), "CustomAbstractList li");

        // Null checks
        List<String> nullList = null;
        Map<String, Integer> nullMap = null;
        expectNpe(() -> sumList(nullList), "null list iter");
        expectNpe(() -> walkListIter0(nullList), "null list li0");
        expectNpe(() -> walkListIterIdx(nullList, 0), "null list li1");
        expectNpe(() -> sumMapKeys(nullMap), "null map keySet");
        expectNpe(() -> sumMapValues(nullMap), "null map values");
        expectNpe(() -> sumMapEntries(nullMap), "null map entrySet");
        check(fusedInTryCatch(null) == -1, "fusedInTryCatch null");
    }

    private static void testCme() {
        // Mutable EMPTY list fail-fast CME
        List<String> emptyMut = new ArrayList<>();
        Iterator<String> eit = emptyMut.iterator();
        emptyMut.add("x");
        expectCme(eit::next, "empty mutable ArrayList CME");

        // Mutable NON-EMPTY list fail-fast CME
        List<String> mutL = new ArrayList<>(Arrays.asList("a", "b"));
        Iterator<String> lit = mutL.iterator();
        mutL.add("c");
        expectCme(lit::next, "non-empty ArrayList CME");

        // Mutable EMPTY HashMap fail-fast CME
        Map<String, Integer> emptyMap = new HashMap<>();
        Iterator<String> emit = emptyMap.keySet().iterator();
        emptyMap.put("x", 1);
        expectCme(emit::next, "empty mutable HashMap CME");

        // Mutable NON-EMPTY HashMap fail-fast CME
        Map<String, Integer> mutM = new HashMap<>();
        mutM.put("a", 1);
        Iterator<Map.Entry<String, Integer>> mit = mutM.entrySet().iterator();
        mutM.put("b", 2);
        expectCme(mit::next, "non-empty HashMap CME");

        // Mutable EMPTY LinkedHashMap and small TreeMap fail-fast CME
        Map<String, Integer> emptyLhm = new LinkedHashMap<>();
        Iterator<Integer> lhit = emptyLhm.values().iterator();
        emptyLhm.put("a", 1);
        expectCme(lhit::next, "empty mutable LinkedHashMap CME");

        // Non-empty small TreeMap fail-fast CME (OpenJDK empty TreeMap iterator throws NSEE before checking modCount)
        Map<String, Integer> mutTm = new TreeMap<>();
        mutTm.put("a", 1);
        Iterator<String> tmit = mutTm.keySet().iterator();
        mutTm.put("b", 2);
        expectCme(tmit::next, "non-empty small TreeMap CME");
    }

    private static void testEscapesAndLiveRanges() {
        List<String> list = Arrays.asList("alpha", "beta", "gamma");
        Iterator<String> retIt = escapeReturnedIter(list);
        clobberStack(64);
        check("alpha".equals(retIt.next()) && "beta".equals(retIt.next()) && "gamma".equals(retIt.next()),
                "returned list iter");

        Map<String, Integer> map = new LinkedHashMap<>();
        map.put("k1", 1);
        map.put("k2", 2);
        Iterator<String> retMapIt = escapeReturnedMapKeyIter(map);
        clobberStack(64);
        check("k1".equals(retMapIt.next()) && "k2".equals(retMapIt.next()) && !retMapIt.hasNext(),
                "returned fused map key iter");

        escapedIter = null;
        escapeFieldIter(list);
        clobberStack(64);
        check("alpha".equals(escapedIter.next()), "field list iter");
        escapedIter = null;

        // Loop-carried iterator stays alive across iterations
        check(escapeLoopCarried(list) == 5 + (4 + 5) + (4 + 5) + 4, "loop-carried iter");
        Map<String, Integer> map2 = new LinkedHashMap<>();
        map2.put("a", 1);
        map2.put("bb", 2);
        map2.put("ccc", 3);
        check(escapeLoopCarriedFusedMap(map2) == 1 + (2 + 1) + (2 + 1), "loop-carried fused map iter");

        // Nested loops over same collection
        List<Integer> nums = Arrays.asList(1, 2, 3);
        check(nestedSameCollection(nums, map) == 36 + 16, "nested same collection");

        // Live local across fused map view iterator
        check(liveLocalAcrossFusedIter(list, map) == (5 + 2 + 5 + 2) + (4 + 2 + 4 + 2) + (5 + 2 + 5 + 2),
                "live local across fused iter");

        // GC mid-iteration when container local is dropped
        check(gcMidIteration() == 10 * 6 + 22 * 7, "gcMidIteration");
        check(gcMidMapIteration() == 24 * 25 / 2, "gcMidMapIteration");
    }

    private static long earlyReturnBeforeIter(boolean skip, List<String> list) {
        if (skip) return -1L;
        long s = 0;
        for (String v : list) s += v.length();
        return s;
    }

    private static void removeAfterExhausted(List<String> list) {
        Iterator<String> it = list.iterator();
        while (it.hasNext()) {
            sinkObj = it.next();
        }
        it.remove();
    }

    private static synchronized void throwMidIter(List<String> list) {
        for (String v : list) {
            if ("boom".equals(v)) throw new IllegalStateException("mid-iter");
            sinkObj = v;
        }
    }

    private static void testExitUnpinEdgeCases() {
        List<String> list = new ArrayList<>(Arrays.asList("ab", "cde", "boom", "f"));
        check(earlyReturnBeforeIter(true, list) == -1L, "earlyReturnBeforeIter skip");
        check(earlyReturnBeforeIter(false, list) == 10L, "earlyReturnBeforeIter run");

        List<String> rem = new ArrayList<>(Arrays.asList("one", "two"));
        removeAfterExhausted(rem);
        check(rem.size() == 1 && "one".equals(rem.get(0)), "removeAfterExhausted");

        boolean caught = false;
        try {
            throwMidIter(list);
        } catch (IllegalStateException expected) {
            caught = true;
        }
        check(caught, "throwMidIter caught");
        System.gc();
    }

    private static long bench(int iters) {
        List<String> list = new ArrayList<>(Arrays.asList("a", "bb", "ccc", "dddd"));
        Map<String, Integer> map = new HashMap<>();
        map.put("k1", 1);
        map.put("k2", 2);
        map.put("k3", 3);
        map.put("k4", 4);
        List<String> single = Collections.singletonList("one");
        long total = 0;
        for (int i = 0; i < iters; i++) {
            total += sumList(list);
            total += sumList(single);
            total += sumMapKeys(map);
            total += sumMapValues(map);
            total += walkListIter0(list);
        }
        return total;
    }

    public static void main(String[] args) {
        if (args.length > 0 && "--bench".equals(args[0])) {
            System.out.println("FR52_STACK_ITER_BENCH " + bench(200000));
            return;
        }
        long b = testBuiltins();
        testListIterator();
        testSubclassesAndNulls();
        testCme();
        testEscapesAndLiveRanges();
        testExitUnpinEdgeCases();
        System.out.println("FR52_STACK_ITER_OK " + b);
    }
}
