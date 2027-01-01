import java.util.AbstractMap;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.Map;
import java.util.Set;
import java.util.SortedMap;
import java.util.TreeMap;
import java.util.concurrent.ConcurrentHashMap;

public class Fr49MapSubclassTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static void checkEq(Object actual, Object expected, String msg) {
        if (actual == null ? expected != null : !actual.equals(expected)) {
            throw new AssertionError("FAIL: " + msg + " expected=" + expected + " actual=" + actual);
        }
    }

    // Delegating IdentityHashMap subclass wrapping entrySet() with Collections.unmodifiableSet.
    static final class UnmodIdentityView<K, V> extends IdentityHashMap<K, V> {
        private static final long serialVersionUID = 1L;
        final IdentityHashMap<K, V> backing;

        UnmodIdentityView(IdentityHashMap<K, V> backing) {
            this.backing = backing;
        }

        @Override public int size() { return backing.size(); }
        @Override public boolean isEmpty() { return backing.isEmpty(); }
        @Override public V get(Object key) { return backing.get(key); }
        @Override public boolean containsKey(Object key) { return backing.containsKey(key); }
        @Override public Set<Map.Entry<K, V>> entrySet() {
            return Collections.unmodifiableSet(backing.entrySet());
        }
        @Override public Set<K> keySet() {
            return Collections.unmodifiableSet(backing.keySet());
        }
        @Override public boolean equals(Object o) { return backing.equals(o); }
        @Override public int hashCode() { return backing.hashCode(); }
    }

    // Delegating HashMap subclass returning backing.entrySet() directly.
    static final class HashMapView<K, V> extends HashMap<K, V> {
        private static final long serialVersionUID = 1L;
        final HashMap<K, V> backing;

        HashMapView(HashMap<K, V> backing) {
            this.backing = backing;
        }

        @Override public int size() { return backing.size(); }
        @Override public V get(Object key) { return backing.get(key); }
        @Override public boolean containsKey(Object key) { return backing.containsKey(key); }
        @Override public Set<Map.Entry<K, V>> entrySet() { return backing.entrySet(); }
    }

    // Subclass delegating super.entrySet() and super.putAll() (must not infinitely recurse).
    static class SuperDelegatingHashMap<K, V> extends HashMap<K, V> {
        private static final long serialVersionUID = 1L;
        int entrySetCalls = 0;
        int putAllCalls = 0;

        @Override public Set<Map.Entry<K, V>> entrySet() {
            entrySetCalls++;
            return Collections.unmodifiableSet(super.entrySet());
        }

        @Override public void putAll(Map<? extends K, ? extends V> m) {
            putAllCalls++;
            super.putAll(m);
        }
    }

    // Subclass returning raw super.entrySet() directly (tests self-putAll snapshotting).
    static class RawSuperEntrySetMap<K, V> extends HashMap<K, V> {
        private static final long serialVersionUID = 1L;
        @Override public Set<Map.Entry<K, V>> entrySet() { return super.entrySet(); }
    }

    // Non-overriding IdentityHashMap subclass.
    static class PlainIdentitySub<K, V> extends IdentityHashMap<K, V> {
        private static final long serialVersionUID = 1L;
    }

    // Delegating TreeMap subclass (tests TreeMap(SortedMap) comparator + entrySet).
    static final class TreeMapView<K, V> extends TreeMap<K, V> {
        private static final long serialVersionUID = 1L;
        final TreeMap<K, V> backing;

        TreeMapView(TreeMap<K, V> backing) { this.backing = backing; }

        @Override public Comparator<? super K> comparator() { return backing.comparator(); }
        @Override public int size() { return backing.size(); }
        @Override public V get(Object k) { return backing.get(k); }
        @Override public boolean containsKey(Object k) { return backing.containsKey(k); }
        @Override public Set<Map.Entry<K, V>> entrySet() { return backing.entrySet(); }
    }

    // Pure AbstractMap subclass.
    static final class SimpleAbsMap<K, V> extends AbstractMap<K, V> {
        private final Set<Map.Entry<K, V>> entries = new LinkedHashSet<>();

        void add(K k, V v) {
            entries.add(new AbstractMap.SimpleImmutableEntry<>(k, v));
        }

        @Override public Set<Map.Entry<K, V>> entrySet() { return entries; }
    }

    private static void testUnmodIdentityView() {
        String k1 = new String("x");
        String k2 = new String("x");
        check(k1 != k2 && k1.equals(k2), "distinct equal keys");

        IdentityHashMap<String, String> backing = new IdentityHashMap<>();
        backing.put(k1, "v1");
        backing.put(k2, "v2");
        backing.put(null, "vnull");
        backing.put("hasNullVal", null);
        UnmodIdentityView<String, String> view = new UnmodIdentityView<>(backing);

        // Verify unmodifiable entrySet preserves Map.Entry elements and blocks mutation.
        Set<Map.Entry<String, String>> es = view.entrySet();
        checkEq(es.size(), 4, "view.entrySet().size()");
        boolean sawEntry = false;
        Iterator<Map.Entry<String, String>> it = es.iterator();
        while (it.hasNext()) {
            Map.Entry<String, String> e = it.next();
            sawEntry = true;
            boolean threw = false;
            try { it.remove(); } catch (UnsupportedOperationException ex) { threw = true; }
            check(threw, "unmodifiable entrySet iterator.remove throws UOE");
            threw = false;
            try { es.remove(e); } catch (UnsupportedOperationException ex) { threw = true; }
            check(threw, "unmodifiable entrySet remove throws UOE");
        }
        check(sawEntry, "saw entries in view.entrySet()");
        boolean clearThrew = false;
        try { es.clear(); } catch (UnsupportedOperationException ex) { clearThrew = true; }
        check(clearThrew, "unmodifiable entrySet clear throws UOE");

        // Copy constructors & putAll.
        IdentityHashMap<String, String> idCopy = new IdentityHashMap<>(view);
        checkEq(idCopy.size(), 4, "idCopy.size");
        checkEq(idCopy.get(k1), "v1", "idCopy.get(k1)");
        checkEq(idCopy.get(k2), "v2", "idCopy.get(k2)");
        checkEq(idCopy.get(new String("x")), null, "idCopy identity miss");
        checkEq(idCopy.get(null), "vnull", "idCopy null key");
        check(idCopy.containsKey("hasNullVal") && idCopy.get("hasNullVal") == null, "idCopy null val");

        IdentityHashMap<String, String> idDst = new IdentityHashMap<>();
        idDst.putAll(view);
        checkEq(idDst.size(), 4, "idDst.size");
        checkEq(idDst.get(k1), "v1", "idDst.get(k1)");
        checkEq(idDst.get(k2), "v2", "idDst.get(k2)");

        // Copying into HashMap / LinkedHashMap collapses equal keys k1 & k2 into 3 entries.
        HashMap<String, String> hmCopy = new HashMap<>(view);
        checkEq(hmCopy.size(), 3, "hmCopy.size");
        check("v1".equals(hmCopy.get("x")) || "v2".equals(hmCopy.get("x")), "hmCopy.get(x)");
        checkEq(hmCopy.get(null), "vnull", "hmCopy null key");
        check(hmCopy.containsKey("hasNullVal") && hmCopy.get("hasNullVal") == null, "hmCopy null val");

        LinkedHashMap<String, String> lhmCopy = new LinkedHashMap<>(view);
        checkEq(lhmCopy.size(), 3, "lhmCopy.size");

        // equals between builtin map and delegating view (distinct keys).
        IdentityHashMap<String, String> single = new IdentityHashMap<>();
        single.put("only", "one");
        single.put("nil", null);
        UnmodIdentityView<String, String> singleView = new UnmodIdentityView<>(single);
        HashMap<String, String> hmEq = new HashMap<>();
        hmEq.put("only", "one");
        hmEq.put("nil", null);
        check(hmEq.equals(singleView), "HashMap.equals(singleView)");
        check(single.equals(singleView), "IdentityHashMap.equals(singleView)");
        check(singleView.equals(single), "singleView.equals(IdentityHashMap)");

        // Empty delegating view.
        UnmodIdentityView<String, String> emptyView = new UnmodIdentityView<>(new IdentityHashMap<>());
        checkEq(new IdentityHashMap<>(emptyView).size(), 0, "empty idCopy");
        checkEq(new HashMap<>(emptyView).size(), 0, "empty hmCopy");
        IdentityHashMap<String, String> stay = new IdentityHashMap<>();
        stay.put(k1, "keep");
        stay.putAll(emptyView);
        checkEq(stay.size(), 1, "putAll empty keeps existing");

        // Collections.unmodifiableMap over delegating view.
        Map<String, String> umap = Collections.unmodifiableMap(singleView);
        checkEq(umap.size(), 2, "unmodifiableMap(singleView).size");
        checkEq(umap.get("only"), "one", "unmodifiableMap(singleView).get");
        boolean umapThrew = false;
        try { umap.put("z", "z"); } catch (UnsupportedOperationException ex) { umapThrew = true; }
        check(umapThrew, "unmodifiableMap throws UOE");

        // Unmodifiable reversed keySet preserves order and blocks iterator.remove.
        LinkedHashMap<String, Integer> ord = new LinkedHashMap<>();
        ord.put("a", 1);
        ord.put("b", 2);
        Set<String> uks = Collections.unmodifiableSet(ord.keySet());
        Iterator<String> kit = uks.iterator();
        checkEq(kit.next(), "a", "uks first");
        boolean kitThrew = false;
        try { kit.remove(); } catch (UnsupportedOperationException ex) { kitThrew = true; }
        check(kitThrew, "uks iterator.remove throws UOE");
    }

    private static void testHashMapView() {
        HashMap<String, String> backing = new HashMap<>();
        backing.put("a", "1");
        backing.put("b", null);
        backing.put(null, "3");
        HashMapView<String, String> view = new HashMapView<>(backing);

        HashMap<String, String> copy = new HashMap<>(view);
        checkEq(copy.size(), 3, "HashMapView copy size");
        checkEq(copy.get("a"), "1", "HashMapView copy a");
        check(copy.containsKey("b") && copy.get("b") == null, "HashMapView copy b");
        checkEq(copy.get(null), "3", "HashMapView copy null");

        IdentityHashMap<String, String> id = new IdentityHashMap<>(view);
        checkEq(id.size(), 3, "HashMapView -> IdentityHashMap size");
        check(copy.equals(view), "copy.equals(HashMapView)");
        check(view.equals(copy), "HashMapView.equals(copy)");

        HashMap<String, String> noNull = new HashMap<>();
        noNull.put("a", "1");
        noNull.put("b", "2");
        HashMapView<String, String> noNullView = new HashMapView<>(noNull);
        ConcurrentHashMap<String, String> chm = new ConcurrentHashMap<>(noNullView);
        checkEq(chm.size(), 2, "CHM(HashMapView) size");
        check(chm.equals(noNullView), "CHM.equals(HashMapView)");
        check(noNullView.equals(chm), "HashMapView.equals(CHM)");
    }

    @SuppressWarnings("serial")
    private static void testNonOverridingAndSuper() {
        HashMap<String, String> dbl = new HashMap<>() {{
            put("a", "b");
            put("c", null);
        }};
        HashMap<String, String> copy = new HashMap<>(dbl);
        checkEq(copy.size(), 2, "double-brace copy size");
        checkEq(copy.get("a"), "b", "double-brace copy a");
        check(copy.containsKey("c") && copy.get("c") == null, "double-brace copy c");

        PlainIdentitySub<String, String> pis = new PlainIdentitySub<>();
        String k = new String("k");
        pis.put(k, "v");
        IdentityHashMap<String, String> pisCopy = new IdentityHashMap<>(pis);
        checkEq(pisCopy.size(), 1, "PlainIdentitySub copy size");
        checkEq(pisCopy.get(k), "v", "PlainIdentitySub copy val");

        SuperDelegatingHashMap<String, String> sdm = new SuperDelegatingHashMap<>();
        sdm.put("k1", "v1");
        sdm.put("k2", "v2");
        HashMap<String, String> fromSdm = new HashMap<>(sdm);
        check(sdm.entrySetCalls >= 1, "SuperDelegatingHashMap entrySet invoked");
        checkEq(fromSdm.size(), 2, "fromSdm size");
        checkEq(fromSdm.get("k1"), "v1", "fromSdm k1");

        sdm.putAll(copy);
        checkEq(sdm.putAllCalls, 1, "SuperDelegatingHashMap putAll invoked once");
        checkEq(sdm.size(), 4, "sdm merged size");

        // Self putAll on plain and overriding subclasses.
        copy.putAll(copy);
        checkEq(copy.size(), 2, "plain self putAll");
        sdm.putAll(sdm);
        checkEq(sdm.size(), 4, "super-delegating self putAll");

        RawSuperEntrySetMap<String, Integer> raw = new RawSuperEntrySetMap<>();
        for (int i = 0; i < 16; i++) raw.put("k" + i, i);
        raw.putAll(raw);
        checkEq(raw.size(), 16, "raw super self putAll");
    }

    private static void testTreeMapViewAndAbstractMap() {
        TreeMap<String, Integer> tb = new TreeMap<>(Comparator.reverseOrder());
        tb.put("a", 1);
        tb.put("c", 3);
        tb.put("b", 2);
        SortedMap<String, Integer> tv = new TreeMapView<>(tb);
        TreeMap<String, Integer> tc = new TreeMap<>(tv);
        checkEq(tc.size(), 3, "TreeMap(TreeMapView) size");
        checkEq(tc.firstKey(), "c", "TreeMap(TreeMapView) preserves comparator firstKey");
        checkEq(tc.lastKey(), "a", "TreeMap(TreeMapView) preserves comparator lastKey");

        SimpleAbsMap<String, String> abs = new SimpleAbsMap<>();
        abs.add("p", "1");
        abs.add("q", null);
        HashMap<String, String> fromAbs = new HashMap<>(abs);
        checkEq(fromAbs.size(), 2, "fromAbs size");
        checkEq(fromAbs.get("p"), "1", "fromAbs p");
        check(fromAbs.containsKey("q") && fromAbs.get("q") == null, "fromAbs q");
        check(fromAbs.equals(abs), "HashMap.equals(AbstractMap)");
        check(abs.equals(fromAbs), "AbstractMap.equals(HashMap)");

        HashMapView<String, String> hmView = new HashMapView<>(fromAbs);
        check(abs.equals(hmView), "AbstractMap.equals(HashMapView)");
    }

    public static void main(String[] args) {
        testUnmodIdentityView();
        testHashMapView();
        testNonOverridingAndSuper();
        testTreeMapViewAndAbstractMap();
        System.out.println("FR49_MAP_SUBCLASS_OK");
    }
}
