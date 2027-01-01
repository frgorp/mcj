import java.util.AbstractCollection;
import java.util.AbstractList;
import java.util.AbstractSequentialList;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.ConcurrentModificationException;
import java.util.EnumSet;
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
import java.util.RandomAccess;
import java.util.SequencedCollection;
import java.util.Set;
import java.util.TreeMap;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicReference;

public final class ColFastPathTest {
    private enum Color { RED, GREEN, BLUE }

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static void churnGc() {
        for (int i = 0; i < 32; i++) {
            byte[] b = new byte[4096];
            if (b[0] == 1) throw new AssertionError();
        }
        System.gc();
    }

    // Mimics ImmutableList inheritance: extends AbstractCollection, implements List directly.
    private static final class DirectList<E> extends AbstractCollection<E> implements List<E>, RandomAccess {
        private final Object[] data;
        DirectList(Object... data) { this.data = data; }
        @Override public int size() { return data.length; }
        @Override @SuppressWarnings("unchecked")
        public E get(int index) {
            if (index < 0 || index >= data.length) throw new IndexOutOfBoundsException("idx=" + index);
            return (E) data[index];
        }
        @Override public Iterator<E> iterator() { return listIterator(0); }
        @Override public boolean addAll(int index, Collection<? extends E> c) { throw new UnsupportedOperationException(); }
        @Override public E set(int index, E element) { throw new UnsupportedOperationException(); }
        @Override public void add(int index, E element) { throw new UnsupportedOperationException(); }
        @Override public E remove(int index) { throw new UnsupportedOperationException(); }
        @Override public int indexOf(Object o) {
            for (int i = 0; i < data.length; i++) if (o == null ? data[i] == null : o.equals(data[i])) return i;
            return -1;
        }
        @Override public int lastIndexOf(Object o) {
            for (int i = data.length - 1; i >= 0; i--) if (o == null ? data[i] == null : o.equals(data[i])) return i;
            return -1;
        }
        @Override public ListIterator<E> listIterator() { return listIterator(0); }
        @Override @SuppressWarnings("unchecked")
        public ListIterator<E> listIterator(final int start) {
            return new ArrayList<E>((Collection<E>) Arrays.asList((E[]) data)).listIterator(start);
        }
        @Override public List<E> subList(int fromIndex, int toIndex) {
            return new DirectList<E>(Arrays.copyOfRange(data, fromIndex, toIndex));
        }
    }

    private static final class SeqOnlyList extends AbstractSequentialList<String> {
        private final LinkedList<String> backing = new LinkedList<String>();
        SeqOnlyList(String... items) { backing.addAll(Arrays.asList(items)); }
        @Override public int size() { return backing.size(); }
        @Override public ListIterator<String> listIterator(int index) { return backing.listIterator(index); }
    }

    private static final class CustomAbstractList extends AbstractList<String> {
        private final String[] items;
        CustomAbstractList(String... items) { this.items = items; }
        @Override public int size() { return items.length; }
        @Override public String get(int index) { return items[index]; }
    }

    private static final class ArrayListSubNoOverride extends ArrayList<String> {}

    private static final class ArrayListSubOverride extends ArrayList<String> {
        private int count;
        @Override public boolean add(String s) { count++; return true; }
        @Override public int size() { return count + 100; }
    }

    private static final class DirectSet extends AbstractCollection<String> implements Set<String> {
        private final String val;
        DirectSet(String val) { this.val = val; }
        @Override public int size() { return val == null ? 0 : 1; }
        @Override public Iterator<String> iterator() {
            return (val == null ? Collections.<String>emptyList() : Collections.singletonList(val)).iterator();
        }
    }

    private static final class CollidingKey {
        final String target;
        CollidingKey(String target) { this.target = target; }
        @Override public int hashCode() { return target.hashCode(); }
        @Override public boolean equals(Object o) {
            return (o instanceof CollidingKey) && target.equals(((CollidingKey) o).target);
        }
    }

    private static final class MutatingHashKey {
        final Map<Object, String> map;
        final int h;
        boolean clearOnHash;
        MutatingHashKey(Map<Object, String> map, int h) { this.map = map; this.h = h; }
        @Override public int hashCode() {
            if (clearOnHash) map.clear();
            return h;
        }
        @Override public boolean equals(Object o) { return this == o; }
    }

    private static void testListAndSequencedFastPaths() {
        List<String> al = new ArrayList<String>();
        al.add("a");
        al.add("b");
        check("a".equals(al.getFirst()), "al getFirst");
        check(al.size() == 2, "al size");

        List<String> sub = al.subList(1, 2);
        check("b".equals(sub.getFirst()) && "b".equals(sub.get(0)), "subList getFirst/get");

        List<String> sync = Collections.synchronizedList(new ArrayList<String>(al));
        check("a".equals(sync.getFirst()) && sync.size() == 2, "sync getFirst");

        ArrayList<String> emptyAl = new ArrayList<String>();
        boolean threw = false;
        try { emptyAl.getFirst(); } catch (NoSuchElementException e) { threw = true; }
        check(threw, "empty al getFirst NSEE");

        List<String> dl = new DirectList<String>("only", "two");
        for (int i = 0; i < 8; i++) {
            check(dl.size() == 2, "dl size");
            check("only".equals(dl.get(0)), "dl get 0");
            check("two".equals(dl.get(1)), "dl get 1");
            check("only".equals(dl.getFirst()), "dl getFirst");
        }
        threw = false;
        try { dl.get(2); } catch (IndexOutOfBoundsException e) { threw = true; }
        check(threw, "dl get oob");

        List<String> emptyDl = new DirectList<String>();
        threw = false;
        try { emptyDl.getFirst(); } catch (NoSuchElementException e) { threw = true; }
        check(threw, "empty dl getFirst NSEE");

        List<String> seq = new SeqOnlyList("s0", "s1");
        check("s0".equals(seq.get(0)) && "s1".equals(seq.get(1)), "seq get");
        check("s0".equals(seq.getFirst()), "seq getFirst");
        threw = false;
        try { seq.get(5); } catch (IndexOutOfBoundsException e) { threw = true; }
        check(threw, "seq get oob");

        List<String> cal = new CustomAbstractList("c0", "c1");
        check("c0".equals(cal.get(0)) && "c0".equals(cal.getFirst()) && cal.size() == 2, "cal");

        Collection<String> subNo = new ArrayListSubNoOverride();
        subNo.add("x");
        check(subNo.size() == 1, "subNo size");
        Collection<String> subOv = new ArrayListSubOverride();
        subOv.add("x");
        check(subOv.size() == 101, "subOv size");

        Collection<String> dset = new DirectSet("z");
        check(dset.size() == 1, "dset size");

        // LinkedHashSet & ArrayDeque & LinkedList
        SequencedCollection<String> lhs = new LinkedHashSet<String>(Arrays.asList("k1", "k2"));
        check("k1".equals(lhs.getFirst()) && lhs.size() == 2, "lhs getFirst/size");
        ArrayDeque<String> dq = new ArrayDeque<String>();
        dq.add("d1");
        dq.add("d2");
        check("d1".equals(dq.getFirst()) && dq.size() == 2, "dq getFirst/size");
        threw = false;
        try { ((Collection<String>) dq).add(null); } catch (NullPointerException e) { threw = true; }
        check(threw, "dq add null NPE");
        LinkedList<String> ll = new LinkedList<String>(Arrays.asList("l1", "l2"));
        check("l1".equals(ll.getFirst()) && ll.size() == 2, "ll getFirst/size");
    }

    private static void testCollectionAddSizeAndFastIter() {
        List<String> al = new ArrayList<String>();
        for (int i = 0; i < 40; i++) check(al.add("v" + i), "al add " + i);
        check(al.size() == 40, "al size 40");

        Collection<String> hs = new HashSet<String>();
        Collection<String> lhs = new LinkedHashSet<String>();
        for (int i = 0; i < 20; i++) {
            String v = "s" + i;
            check(hs.add(v), "hs add new");
            check(!hs.add(v), "hs add dup");
            check(lhs.add(v), "lhs add new");
            check(!lhs.add(v), "lhs add dup");
        }
        check(hs.size() == 20 && lhs.size() == 20, "set sizes");
        check(hs.add(null) && !hs.add(null) && hs.size() == 21, "hs null");

        EnumSet<Color> es = EnumSet.noneOf(Color.class);
        check(es.add(Color.RED) && !es.add(Color.RED) && es.add(Color.BLUE) && es.size() == 2, "enumset");

        // Unmodifiable set rejects add
        Set<String> us = Collections.unmodifiableSet(new HashSet<String>());
        boolean threw = false;
        try { us.add("x"); } catch (UnsupportedOperationException e) { threw = true; }
        check(threw, "unmod set add UOE");

        // McjFastIter LIST / FLAT_KEYS / FLAT_VALS CME & NSEE
        Iterator<String> lit = al.iterator();
        check("v0".equals(lit.next()), "lit next");
        al.add("extra");
        threw = false;
        try { lit.next(); } catch (ConcurrentModificationException e) { threw = true; }
        check(threw, "lit CME");

        Iterator<String> lit2 = al.subList(0, 1).iterator();
        check("v0".equals(lit2.next()), "sub lit next");
        threw = false;
        try { lit2.next(); } catch (NoSuchElementException e) { threw = true; }
        check(threw, "sub lit NSEE");

        HashMap<String, String> hm = new HashMap<String, String>();
        hm.put("a", "1");
        hm.put("b", "2");
        Iterator<String> kit = hm.keySet().iterator();
        Iterator<String> vit = hm.values().iterator();
        check(kit.hasNext() && kit.next() != null, "kit 1");
        check(vit.hasNext() && vit.next() != null, "vit 1");
        check(kit.next() != null, "kit 2");
        threw = false;
        try { kit.next(); } catch (NoSuchElementException e) { threw = true; }
        check(threw, "kit NSEE");
        hm.put("c", "3");
        threw = false;
        try { vit.next(); } catch (ConcurrentModificationException e) { threw = true; }
        check(threw, "vit CME");

        // LinkedHashMap iteration order
        LinkedHashMap<String, Integer> lhm = new LinkedHashMap<String, Integer>();
        lhm.put("x", 1);
        lhm.put("y", 2);
        lhm.put("z", 3);
        List<String> order = new ArrayList<String>(lhm.keySet());
        check(Arrays.asList("x", "y", "z").equals(order), "lhm key order");
    }

    private static void testMapAndChmFastPaths() throws Exception {
        Map<Object, String> hm = new HashMap<Object, String>();
        check(hm.get("missing") == null && !hm.containsKey("missing"), "empty hm");
        hm.put(null, "nil");
        check("nil".equals(hm.get(null)) && hm.containsKey(null), "hm null key");
        hm.put("alpha", "A");
        String alphaDup = new String(new char[]{'a', 'l', 'p', 'h', 'a'});
        check("A".equals(hm.get("alpha")) && "A".equals(hm.get(alphaDup)), "hm str get");
        check(hm.containsKey(alphaDup) && !hm.containsKey("beta"), "hm str ck");

        // Non-String key colliding with String hash precedes real String entry
        Map<Object, String> asym = new HashMap<Object, String>();
        asym.put(new CollidingKey("alpha"), "COLL");
        check(asym.get(alphaDup) == null && !asym.containsKey(alphaDup), "coll str miss");
        asym.put("alpha", "REAL");
        check("REAL".equals(asym.get(alphaDup)) && asym.containsKey(alphaDup), "coll str hit");
        check("COLL".equals(asym.get(new CollidingKey("alpha"))), "coll obj hit");

        // Re-entrant hashCode() clearing map
        Map<Object, String> reent = new HashMap<Object, String>();
        MutatingHashKey mk = new MutatingHashKey(reent, 42);
        reent.put(mk, "val");
        mk.clearOnHash = true;
        check(reent.get(mk) == null, "reentrant get after clear");
        reent.put(mk, "val");
        check(!reent.containsKey(mk), "reentrant ck after clear");

        // Access-order LinkedHashMap
        LinkedHashMap<String, String> lru = new LinkedHashMap<String, String>(16, 0.75f, true);
        lru.put("a", "1");
        lru.put("b", "2");
        check("1".equals(lru.get("a")), "lru get");
        check(Arrays.asList("b", "a").equals(new ArrayList<String>(lru.keySet())), "lru order");

        // ConcurrentHashMap init capacity (lazy) + putIfAbsent hit/miss/tombstone reuse
        ConcurrentHashMap<String, Integer> chm = new ConcurrentHashMap<String, Integer>(512, 0.75f, 4);
        check(chm.isEmpty(), "chm empty");
        for (int i = 0; i < 600; i++) {
            String k = "k" + i;
            check(chm.putIfAbsent(k, i) == null, "chm pia miss " + i);
            check(Integer.valueOf(i).equals(chm.putIfAbsent(k, i + 1000)), "chm pia hit " + i);
        }
        for (int i = 0; i < 300; i++) check(chm.remove("k" + i) != null, "chm remove " + i);
        for (int i = 0; i < 300; i++) check(chm.putIfAbsent("k" + i, i + 2000) == null, "chm tomb reuse " + i);
        check(chm.size() == 600 && Integer.valueOf(2005).equals(chm.get("k5")), "chm post tomb");

        // Concurrent putIfAbsent race
        final ConcurrentHashMap<String, Integer> rchm = new ConcurrentHashMap<String, Integer>(256);
        final CountDownLatch start = new CountDownLatch(1);
        final CountDownLatch done = new CountDownLatch(4);
        final AtomicReference<Throwable> err = new AtomicReference<Throwable>();
        for (int t = 0; t < 4; t++) {
            final int tid = t;
            new Thread(new Runnable() {
                @Override public void run() {
                    try {
                        start.await();
                        for (int i = 0; i < 400; i++) {
                            String k = "rk" + i;
                            Integer prev = rchm.putIfAbsent(k, tid);
                            if (prev != null && !prev.equals(rchm.get(k))) {
                                throw new AssertionError("inconsistent value for " + k);
                            }
                        }
                    } catch (Throwable ex) {
                        err.compareAndSet(null, ex);
                    } finally {
                        done.countDown();
                    }
                }
            }).start();
        }
        start.countDown();
        done.await();
        if (err.get() != null) throw new AssertionError("concurrent chm err", err.get());
        check(rchm.size() == 400, "rchm size");
    }

    private static void testGcPinningSites() {
        List<String> dst = new ArrayList<String>();
        for (int r = 0; r < 10; r++) {
            List<String> src = new DirectList<String>("p0", "p1", "p2", "p3", "p4", "p5", "p6", "p7");
            dst.clear();
            dst.addAll(src);
            Object[] a1 = new DirectList<String>("q0", "q1", "q2", "q3", "q4", "q5").toArray();
            String[] a2 = new DirectList<String>("r0", "r1", "r2", "r3", "r4", "r5").toArray(new String[0]);
            List<String> ul = Collections.unmodifiableList(new DirectList<String>("u0", "u1", "u2", "u3", "u4"));
            Collection<String> uc = Collections.unmodifiableCollection(new DirectSet("c0"));
            if ((r & 3) == 0) churnGc();
            check(dst.size() == 8 && "p7".equals(dst.get(7)), "addAll pin");
            check(a1.length == 6 && "q5".equals(a1[5]), "toArray pin");
            check(a2.length == 6 && "r5".equals(a2[5]), "toArrayT pin");
            check(ul.size() == 5 && "u4".equals(ul.get(4)), "unmodList pin");
            check(uc.size() == 1 && "c0".equals(uc.iterator().next()), "unmodCol pin");
        }
    }

    @SuppressWarnings("unchecked")
    private static void testIdentityAndKeySetFastPaths() {
        // IdentityHashMap get/containsKey/put incl. null key & value
        Map<Object, String> ihm = new IdentityHashMap<Object, String>();
        String s1 = new String(new char[]{'x', 'y'});
        String s2 = new String(new char[]{'x', 'y'});
        check(ihm.get(s1) == null && !ihm.containsKey(s1), "ihm empty");
        ihm.put(s1, "one");
        ihm.put(null, "nil");
        check("one".equals(ihm.get(s1)) && ihm.containsKey(s1), "ihm hit");
        check(ihm.get(s2) == null && !ihm.containsKey(s2), "ihm identity miss");
        check("nil".equals(ihm.get(null)) && ihm.containsKey(null), "ihm null key");
        ihm.put(s2, null);
        check(ihm.get(s2) == null && ihm.containsKey(s2), "ihm null val");

        // Collections.newSetFromMap(IdentityHashMap): hit/miss/null/tombstone/underlying null val/unmod
        IdentityHashMap<Object, Boolean> backing = new IdentityHashMap<Object, Boolean>();
        Set<Object> iset = Collections.newSetFromMap(backing);
        Object[] objs = new Object[128];
        for (int i = 0; i < objs.length; i++) objs[i] = new Object();
        for (int i = 0; i < objs.length; i++) {
            check(iset.add(objs[i]), "iset add new " + i);
            check(!iset.add(objs[i]), "iset add dup " + i);
        }
        check(iset.add(null) && !iset.add(null), "iset null");
        for (int i = 0; i < 64; i++) check(iset.remove(objs[i]), "iset remove " + i);
        for (int i = 0; i < 64; i++) check(iset.add(objs[i]), "iset tomb reuse " + i);
        Object nullValKey = new Object();
        backing.put(nullValKey, null);
        check(iset.add(nullValKey), "iset overwrite null val returns true");
        check(Boolean.TRUE.equals(backing.get(nullValKey)), "iset stored TRUE");
        check(!iset.add(nullValKey), "iset dup after TRUE");

        Set<Object> uiset = Collections.unmodifiableSet(iset);
        boolean threw = false;
        try { uiset.add(new Object()); } catch (UnsupportedOperationException e) { threw = true; }
        check(threw, "unmod iset UOE");

        // CHM.newKeySet() hit/miss/tombstone/null NPE
        Set<String> cks = ConcurrentHashMap.newKeySet();
        for (int i = 0; i < 200; i++) {
            String k = "ck" + i;
            check(cks.add(k), "cks add new " + i);
            check(!cks.add(k), "cks add dup " + i);
        }
        for (int i = 0; i < 100; i++) check(cks.remove("ck" + i), "cks remove " + i);
        for (int i = 0; i < 100; i++) check(cks.add("ck" + i), "cks tomb reuse " + i);
        threw = false;
        try { cks.add(null); } catch (NullPointerException e) { threw = true; }
        check(threw, "cks null NPE");

        // newSetFromMap(ConcurrentHashMap)
        ConcurrentHashMap<String, Boolean> cback = new ConcurrentHashMap<String, Boolean>();
        Set<String> cset = Collections.newSetFromMap(cback);
        check(cset.add("a") && !cset.add("a"), "cset add");
        cback.put("b", Boolean.FALSE);
        check(!cset.add("b") && Boolean.TRUE.equals(cback.get("b")), "cset put overwrites FALSE");

        // synchronizedSet
        Set<String> sset = Collections.synchronizedSet(new HashSet<String>());
        check(sset.add("p") && !sset.add("p") && sset.size() == 1, "sset");

        // Map keySet/entrySet and CHM.keySet() share MCJ_CID_SET / MCJ_CID_CHM_KEY_SET_VIEW and must throw UOE on add
        HashMap<String, String> hm = new HashMap<String, String>();
        threw = false;
        try { hm.keySet().add("k"); } catch (UnsupportedOperationException e) { threw = true; }
        check(threw, "keySet add UOE");
        threw = false;
        try { ((Collection<Object>) (Collection<?>) hm.entrySet()).add("e"); } catch (UnsupportedOperationException e) { threw = true; }
        check(threw, "entrySet add UOE");
        ConcurrentHashMap<String, String> chmView = new ConcurrentHashMap<String, String>();
        threw = false;
        try { chmView.keySet().add("bad"); } catch (UnsupportedOperationException e) { threw = true; }
        check(threw && !chmView.containsKey("bad"), "chm keySet add UOE");
        threw = false;
        try { Collections.synchronizedSet(chmView.keySet()).add("bad2"); } catch (UnsupportedOperationException e) { threw = true; }
        check(threw && !chmView.containsKey("bad2"), "sync chm keySet add UOE");
    }

    private static void testGetOrDefaultAndPreSize() {
        String def = "DEFAULT";
        String alphaDup = new String(new char[]{'a', 'l', 'p', 'h', 'a'});
        String betaDup = new String(new char[]{'b', 'e', 't', 'a'});
        String uncached = new String(new char[]{'u', 'n', 'c', '1'});

        // HashMap (constructed via (int, float) to exercise rt_Map_init_IF reserve)
        Map<Object, String> hm = new HashMap<Object, String>(16, 0.75f);
        check(def == hm.getOrDefault("missing", def), "hm empty god");
        check(hm.getOrDefault("missing", null) == null, "hm empty god null def");
        check(def == hm.getOrDefault(null, def), "hm empty god null key");
        hm.put("alpha", "A");
        hm.put("beta", null);
        hm.put(null, "NIL");
        check("A".equals(hm.getOrDefault("alpha", def)), "hm str id hit");
        check("A".equals(hm.getOrDefault(alphaDup, def)), "hm str dup hit");
        check(hm.getOrDefault("beta", def) == null, "hm str id null val");
        check(hm.getOrDefault(betaDup, def) == null, "hm str dup null val");
        check(def == hm.getOrDefault(uncached, def), "hm str uncached miss");
        check("NIL".equals(hm.getOrDefault(null, def)), "hm null key hit");
        hm.put(null, null);
        check(hm.getOrDefault(null, def) == null, "hm null key null val");

        // Hash collision with non-String key preceding real String & null value
        Map<Object, String> coll = new HashMap<Object, String>();
        CollidingKey ck = new CollidingKey("alpha");
        coll.put(ck, "COLL");
        check(def == coll.getOrDefault(alphaDup, def), "coll god str miss");
        coll.put("alpha", null);
        check(coll.getOrDefault(alphaDup, def) == null, "coll god str null val");
        check("COLL".equals(coll.getOrDefault(new CollidingKey("alpha"), def)), "coll god obj hit");

        // Re-entrant hashCode() clearing map
        Map<Object, String> reent = new HashMap<Object, String>();
        MutatingHashKey mk = new MutatingHashKey(reent, 77);
        reent.put(mk, "V");
        mk.clearOnHash = true;
        check(def == reent.getOrDefault(mk, def), "reentrant god after clear");

        // LinkedHashMap: insertion-order & access-order
        LinkedHashMap<String, String> lhm = new LinkedHashMap<String, String>(8, 0.75f);
        lhm.put("k1", "v1");
        lhm.put("k2", null);
        check("v1".equals(lhm.getOrDefault("k1", def)), "lhm hit");
        check(lhm.getOrDefault("k2", def) == null, "lhm null val");
        check(def == lhm.getOrDefault("k3", def), "lhm miss");

        LinkedHashMap<String, String> lru = new LinkedHashMap<String, String>(8, 0.75f, true);
        lru.put("a", "1");
        lru.put("b", "2");
        lru.put("c", null);
        check(def == lru.getOrDefault("absent", def), "lru god miss");
        check(Arrays.asList("a", "b", "c").equals(new ArrayList<String>(lru.keySet())), "lru miss keeps order");
        check("1".equals(lru.getOrDefault("a", def)), "lru god hit");
        check(Arrays.asList("b", "c", "a").equals(new ArrayList<String>(lru.keySet())), "lru hit moves to tail");
        check(lru.getOrDefault("c", def) == null, "lru god null val");
        check(Arrays.asList("b", "a", "c").equals(new ArrayList<String>(lru.keySet())), "lru null val moves to tail");

        // IdentityHashMap: hit, identity miss, present null val, null key
        Map<Object, String> ihm = new IdentityHashMap<Object, String>();
        String i1 = new String(new char[]{'i', 'd'});
        String i2 = new String(new char[]{'i', 'd'});
        check(def == ihm.getOrDefault(i1, def), "ihm empty god");
        ihm.put(i1, "I1");
        ihm.put(i2, null);
        ihm.put(null, "INIL");
        check("I1".equals(ihm.getOrDefault(i1, def)), "ihm god hit");
        check(ihm.getOrDefault(i2, def) == null, "ihm god null val");
        check(def == ihm.getOrDefault(new String(new char[]{'i', 'd'}), def), "ihm god identity miss");
        check("INIL".equals(ihm.getOrDefault(null, def)), "ihm god null key");
        ihm.put(null, null);
        check(ihm.getOrDefault(null, def) == null, "ihm god null key null val");

        // ConcurrentHashMap: empty, identity hit, dup hit, collision, miss, null key NPE
        ConcurrentHashMap<Object, String> chm = new ConcurrentHashMap<Object, String>();
        check(def == chm.getOrDefault("x", def), "chm empty god");
        boolean threw = false;
        try { chm.getOrDefault(null, def); } catch (NullPointerException e) { threw = true; }
        check(threw, "chm empty god null NPE");
        chm.put("alpha", "CA");
        chm.put(new CollidingKey("alpha"), "CC");
        check("CA".equals(chm.getOrDefault("alpha", def)), "chm god str id");
        check("CA".equals(chm.getOrDefault(alphaDup, def)), "chm god str dup");
        check("CC".equals(chm.getOrDefault(new CollidingKey("alpha"), def)), "chm god coll dup");
        check(def == chm.getOrDefault("missing", def), "chm god miss");
        check(def == chm.getOrDefault(new CollidingKey("other"), def), "chm god obj miss");
        threw = false;
        try { chm.getOrDefault(null, def); } catch (NullPointerException e) { threw = true; }
        check(threw, "chm god null NPE");

        // TreeMap & synchronizedMap
        Map<String, String> tm = new TreeMap<String, String>();
        tm.put("t1", "T1");
        tm.put("t2", null);
        check("T1".equals(tm.getOrDefault("t1", def)), "tm god hit");
        check(tm.getOrDefault("t2", def) == null, "tm god null val");
        check(def == tm.getOrDefault("t3", def), "tm god miss");

        Map<String, String> sm = Collections.synchronizedMap(new HashMap<String, String>());
        sm.put("s1", "S1");
        sm.put("s2", null);
        check("S1".equals(sm.getOrDefault("s1", def)), "sm god hit");
        check(sm.getOrDefault("s2", def) == null, "sm god null val");
        check(def == sm.getOrDefault("s3", def), "sm god miss");

        // Copy constructors & putAll into empty map/set (exercises pre-size path)
        HashMap<String, Integer> big = new HashMap<String, Integer>();
        for (int i = 0; i < 300; i++) big.put("bk" + i, i);
        HashMap<String, Integer> bigCopy = new HashMap<String, Integer>(big);
        check(bigCopy.size() == 300 && Integer.valueOf(299).equals(bigCopy.get("bk299")), "hm copy ctor");
        ConcurrentHashMap<String, Integer> bigChm = new ConcurrentHashMap<String, Integer>(big);
        HashMap<String, Integer> fromChm = new HashMap<String, Integer>(bigChm);
        check(fromChm.size() == 300 && Integer.valueOf(42).equals(fromChm.get("bk42")), "hm from chm");
        HashSet<String> hsSrc = new HashSet<String>(big.keySet());
        HashSet<String> hsCopy = new HashSet<String>(hsSrc);
        check(hsCopy.size() == 300 && hsCopy.contains("bk150"), "hs copy ctor");

        // Invalid (cap, lf) arguments still throw IAE
        threw = false;
        try { new HashMap<String, String>(-1, 0.75f); } catch (IllegalArgumentException e) { threw = true; }
        check(threw, "hm neg cap IAE");
        threw = false;
        try { new HashMap<String, String>(16, Float.NaN); } catch (IllegalArgumentException e) { threw = true; }
        check(threw, "hm nan lf IAE");
    }

    public static void main(String[] args) throws Exception {
        testListAndSequencedFastPaths();
        testCollectionAddSizeAndFastIter();
        testMapAndChmFastPaths();
        testIdentityAndKeySetFastPaths();
        testGetOrDefaultAndPreSize();
        testGcPinningSites();
        System.out.println("COL_FAST_PATH_OK");
    }
}
