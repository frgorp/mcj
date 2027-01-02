import java.io.Serializable;
import java.util.AbstractList;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.Comparator;
import java.util.ConcurrentModificationException;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Hashtable;
import java.util.IdentityHashMap;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.LinkedList;
import java.util.List;
import java.util.ListIterator;
import java.util.Map;
import java.util.NoSuchElementException;
import java.util.Properties;
import java.util.Random;
import java.util.RandomAccess;
import java.util.Set;
import java.util.SortedMap;
import java.util.TreeMap;
import java.util.TreeSet;

public class Fr8R8AllocOptTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static void expectUoe(Runnable r, String msg) {
        try {
            r.run();
        } catch (UnsupportedOperationException expected) {
            return;
        }
        throw new AssertionError("FAIL (expected UOE): " + msg);
    }

    private static void expectIoobe(Runnable r, String msg) {
        try {
            r.run();
        } catch (IndexOutOfBoundsException expected) {
            return;
        }
        throw new AssertionError("FAIL (expected IOOBE): " + msg);
    }

    private static void churnGc() {
        for (int i = 0; i < 64; i++) {
            byte[] b = new byte[4096];
            if (b[0] != 0) throw new AssertionError("non-zero");
        }
        System.gc();
    }

    private static void testSingletonListCommon(final List<String> sl, final String elem, String label, boolean singletonSemantics) {
        check(sl.size() == 1, label + ": size");
        check(!sl.isEmpty(), label + ": !isEmpty");
        check(elem.equals(sl.get(0)), label + ": get(0)");
        expectIoobe(new Runnable() { public void run() { sl.get(-1); } }, label + ": get(-1)");
        expectIoobe(new Runnable() { public void run() { sl.get(1); } }, label + ": get(1)");

        check(sl.contains(elem), label + ": contains present");
        check(!sl.contains("other"), label + ": contains absent");
        if (singletonSemantics) check(!sl.contains(null), label + ": contains null");
        check(sl.containsAll(Collections.singletonList(elem)), label + ": containsAll self");
        check(!sl.containsAll(Arrays.asList(elem, "z")), label + ": containsAll miss");
        check(sl.indexOf(elem) == 0, label + ": indexOf present");
        check(sl.indexOf("other") == -1, label + ": indexOf absent");
        check(sl.lastIndexOf(elem) == 0, label + ": lastIndexOf present");
        check(sl.lastIndexOf("other") == -1, label + ": lastIndexOf absent");

        check(sl instanceof List, label + ": instanceof List");
        check(sl instanceof Collection, label + ": instanceof Collection");
        check(sl instanceof RandomAccess, label + ": instanceof RandomAccess");
        check(sl instanceof Serializable, label + ": instanceof Serializable");
        if (singletonSemantics) check(sl instanceof AbstractList, label + ": instanceof AbstractList");

        final Iterator<String> it = sl.iterator();
        check(it.hasNext(), label + ": it.hasNext 0");
        check(elem.equals(it.next()), label + ": it.next");
        check(!it.hasNext(), label + ": it.hasNext 1");
        try {
            it.next();
            throw new AssertionError("FAIL: " + label + " it.next NSEE");
        } catch (NoSuchElementException expected) {
        }
        expectUoe(new Runnable() { public void run() { it.remove(); } }, label + ": it.remove");

        final ListIterator<String> li0 = sl.listIterator();
        check(li0.hasNext() && !li0.hasPrevious(), label + ": li0 bounds");
        check(li0.nextIndex() == 0 && li0.previousIndex() == -1, label + ": li0 indices");
        check(elem.equals(li0.next()), label + ": li0 next");
        check(!li0.hasNext() && li0.hasPrevious(), label + ": li0 after next");
        check(li0.nextIndex() == 1 && li0.previousIndex() == 0, label + ": li0 indices after next");
        expectUoe(new Runnable() { public void run() { li0.set("y"); } }, label + ": li0 set");
        expectUoe(new Runnable() { public void run() { li0.add("y"); } }, label + ": li0 add");
        expectUoe(new Runnable() { public void run() { li0.remove(); } }, label + ": li0 remove");
        check(elem.equals(li0.previous()), label + ": li0 previous");
        try {
            li0.previous();
            throw new AssertionError("FAIL: " + label + " li0 previous NSEE");
        } catch (NoSuchElementException expected) {
        }

        ListIterator<String> li1 = sl.listIterator(1);
        check(!li1.hasNext() && li1.hasPrevious(), label + ": li1 bounds");
        check(li1.nextIndex() == 1 && li1.previousIndex() == 0, label + ": li1 indices");
        check(elem.equals(li1.previous()), label + ": li1 previous");
        expectIoobe(new Runnable() { public void run() { sl.listIterator(-1); } }, label + ": li(-1)");
        expectIoobe(new Runnable() { public void run() { sl.listIterator(2); } }, label + ": li(2)");

        Object[] oa = sl.toArray();
        check(oa.length == 1 && elem.equals(oa[0]), label + ": toArray()");
        String[] sa0 = sl.toArray(new String[0]);
        check(sa0.length == 1 && elem.equals(sa0[0]), label + ": toArray(String[0])");
        String[] sa3 = new String[] { "a", "b", "c" };
        String[] sa3r = sl.toArray(sa3);
        check(sa3r == sa3 && elem.equals(sa3r[0]) && sa3r[1] == null && "c".equals(sa3r[2]), label + ": toArray(String[3])");

        List<String> emptySub = sl.subList(0, 0);
        check(emptySub.isEmpty(), label + ": subList(0,0)");
        List<String> emptySub1 = sl.subList(1, 1);
        check(emptySub1.isEmpty(), label + ": subList(1,1)");
        List<String> fullSub = sl.subList(0, 1);
        check(fullSub.size() == 1 && elem.equals(fullSub.get(0)), label + ": subList(0,1)");
        expectIoobe(new Runnable() { public void run() { sl.subList(-1, 1); } }, label + ": subList(-1,1)");
        expectIoobe(new Runnable() { public void run() { sl.subList(0, 2); } }, label + ": subList(0,2)");
        try {
            sl.subList(1, 0);
            throw new AssertionError("FAIL (expected IAE): " + label + ": subList(1,0)");
        } catch (IllegalArgumentException expected) {
        }

        ArrayList<String> al = new ArrayList<String>();
        al.add(elem);
        check(sl.equals(sl), label + ": equals self");
        check(sl.equals(Collections.singletonList(new String(elem.toCharArray()))), label + ": equals singleton");
        check(sl.equals(al) && al.equals(sl), label + ": equals ArrayList");
        check(!sl.equals(Collections.singletonList("diff")), label + ": !equals diff");
        check(!sl.equals(Arrays.asList(elem, "b")), label + ": !equals len2");
        check(!sl.equals(Collections.singleton(elem)), label + ": !equals Set");
        check(!sl.equals(null), label + ": !equals null");
        check(sl.hashCode() == 31 + elem.hashCode(), label + ": hashCode");
        check(("[" + elem + "]").equals(sl.toString()), label + ": toString");

        if (singletonSemantics) sl.sort(null); // no-op on Collections.singletonList
        Collections.reverse(sl);
        Collections.rotate(sl, 3);

        List<String> ul = Collections.unmodifiableList(sl);
        check(ul.size() == 1 && elem.equals(ul.get(0)), label + ": unmodifiableList");
        Collection<String> uc = Collections.unmodifiableCollection(sl);
        check(uc.size() == 1 && uc.contains(elem), label + ": unmodifiableCollection");
        List<String> syl = Collections.synchronizedList(sl);
        check(syl.size() == 1 && elem.equals(syl.get(0)), label + ": synchronizedList");

        ArrayList<String> dst = new ArrayList<String>(Arrays.asList("old1", "old2"));
        Collections.copy(dst, sl);
        check(elem.equals(dst.get(0)) && "old2".equals(dst.get(1)), label + ": copy src=sl");
        expectUoe(new Runnable() { public void run() { Collections.copy(sl, Collections.singletonList("z")); } }, label + ": copy dst=sl");

        ArrayList<String> sink = new ArrayList<String>();
        check(sink.addAll(sl) && sink.size() == 1 && elem.equals(sink.get(0)), label + ": ArrayList.addAll(sl)");
        HashSet<String> hs = new HashSet<String>();
        check(hs.addAll(sl) && hs.contains(elem) && !hs.addAll(sl), label + ": HashSet.addAll(sl)");

        expectUoe(new Runnable() { public void run() { sl.add("y"); } }, label + ": add");
        expectUoe(new Runnable() { public void run() { sl.add(0, "y"); } }, label + ": add(0,y)");
        expectUoe(new Runnable() { public void run() { sl.addAll(Collections.singletonList("y")); } }, label + ": addAll");
        expectUoe(new Runnable() { public void run() { sl.addAll(0, Collections.singletonList("y")); } }, label + ": addAll(0,c)");
        expectUoe(new Runnable() { public void run() { sl.set(0, "y"); } }, label + ": set");
        expectUoe(new Runnable() { public void run() { sl.remove(elem); } }, label + ": remove(elem)");
        expectUoe(new Runnable() { public void run() { sl.remove(0); } }, label + ": remove(0)");
        expectUoe(new Runnable() { public void run() { sl.clear(); } }, label + ": clear");
        expectUoe(new Runnable() { public void run() { Collections.fill(sl, "y"); } }, label + ": fill");
        expectUoe(new Runnable() { public void run() { Collections.swap(sl, 0, 0); } }, label + ": swap(0,0)");
    }

    private static void testSingletonLists() {
        testSingletonListCommon(Collections.singletonList("hello"), "hello", "singletonList", true);
        testSingletonListCommon(List.of("world"), "world", "List.of(1)", false);

        try {
            List.of((String) null);
            throw new AssertionError("FAIL: List.of(null) NPE");
        } catch (NullPointerException expected) {
        }

        final List<String> nullSl = Collections.singletonList(null);
        check(nullSl.size() == 1 && nullSl.get(0) == null, "null singleton get");
        check(nullSl.contains(null) && !nullSl.contains("a"), "null singleton contains");
        check(nullSl.indexOf(null) == 0 && nullSl.lastIndexOf(null) == 0, "null singleton indexOf");
        check(nullSl.hashCode() == 31, "null singleton hashCode");
        check("[null]".equals(nullSl.toString()), "null singleton toString");
        check(nullSl.equals(Collections.singletonList(null)), "null singleton equals");
        check(!nullSl.equals(Collections.singletonList("a")), "null singleton !equals non-null");
        expectUoe(new Runnable() { public void run() { nullSl.remove(null); } }, "null singleton remove(null)");
        try {
            List.copyOf(nullSl);
            throw new AssertionError("FAIL: List.copyOf(singletonList(null)) NPE");
        } catch (NullPointerException expected) {
        }
        List<String> orig = Collections.singletonList("copy");
        List<String> copied = List.copyOf(orig);
        check(copied.size() == 1 && "copy".equals(copied.get(0)), "List.copyOf(singletonList)");

        // GC retention for freshly allocated element inside singletonList and its iterator
        List<String> gcList = Collections.singletonList(new String(new char[] { 'g', 'c', '_', '4', '2' }));
        Iterator<String> gcIt = Collections.singletonList(new String(new char[] { 'i', 't', '_', '9', '9' })).iterator();
        churnGc();
        check("gc_42".equals(gcList.get(0)), "singletonList GC retention");
        check("it_99".equals(gcIt.next()), "singletonIter GC retention");
    }

    private static void testStringBuilderAndBuffer() {
        StringBuilder empty = new StringBuilder();
        check(empty.length() == 0 && "".equals(empty.toString()), "sb empty");

        // Inline (<= 12) and boundary crossing 12 -> 13
        StringBuilder sb = new StringBuilder("0123456789ab");
        check(sb.length() == 12 && "0123456789ab".equals(sb.toString()), "sb inline 12");
        sb.append('c');
        check(sb.length() == 13 && "0123456789abc".equals(sb.toString()), "sb grow 12->13");
        sb.append("DEF").append(123).append(true).append(4.5);
        check("0123456789abcDEF123true4.5".equals(sb.toString()), "sb append chain");

        // Self-append and self-insert
        StringBuilder self = new StringBuilder("ab");
        self.append((CharSequence) self);
        check("abab".equals(self.toString()), "sb self-append");
        self.insert(2, (CharSequence) self, 0, self.length());
        check("abababab".equals(self.toString()), "sb self-insert");
        self.insert(4, "0123456789XYZ", 10, 13);
        check("ababXYZabab".equals(self.toString()), "sb insert slice");
        self.insert(0, 77);
        self.insert(self.length(), 88L);
        self.insert(2, '!');
        check("77!ababXYZabab88".equals(self.toString()), "sb insert prims");

        // delete, deleteCharAt, replace, indexOf, lastIndexOf, substring
        sb.delete(0, 10);
        check(sb.toString().startsWith("abcDEF"), "sb delete");
        sb.deleteCharAt(0);
        check(sb.toString().startsWith("bcDEF"), "sb deleteCharAt");
        sb.replace(0, 2, "LONG_REPLACEMENT_12345");
        check(sb.indexOf("REPLACEMENT") == 5, "sb indexOf");
        check(sb.lastIndexOf("2") > 0, "sb lastIndexOf");
        check("LONG".equals(sb.toString().substring(0, 4)), "sb substring");

        // reverse including surrogate pair
        StringBuilder rev = new StringBuilder("a\uD83D\uDE00b");
        rev.reverse();
        check("b\uD83D\uDE00a".equals(rev.toString()), "sb reverse surrogate");

        // setLength grow with NUL and shrink + trimToSize (back to inline and heap shrink)
        StringBuilder sl = new StringBuilder(100);
        sl.append("hi");
        sl.setLength(5);
        check(sl.length() == 5 && sl.charAt(2) == '\0' && sl.charAt(4) == '\0', "sb setLength grow");
        sl.setLength(2);
        sl.trimToSize();
        check("hi".equals(sl.toString()), "sb trimToSize to inline");
        sl.append("0123456789abcdefghijklmnopqrstuvwxyz");
        sl.setLength(20);
        sl.trimToSize();
        check(sl.length() == 20 && "hi0123456789abcdefgh".equals(sl.toString()), "sb trimToSize heap");

        // Large (> 1024, > 5000) + GC retention
        StringBuilder big = new StringBuilder();
        big.ensureCapacity(6000);
        for (int i = 0; i < 5500; i++) {
            big.append((char) ('a' + (i % 26)));
        }
        churnGc();
        check(big.length() == 5500, "sb big length");
        check(big.charAt(0) == 'a' && big.charAt(5499) == (char) ('a' + (5499 % 26)), "sb big chars");
        check(big.charAt(1500) == (char) ('a' + (1500 % 26)), "sb big mid");

        // StringBuffer smoke
        StringBuffer sbuf = new StringBuffer("buf_");
        sbuf.append("0123456789abcdef");
        churnGc();
        check("buf_0123456789abcdef".equals(sbuf.toString()), "sbuf heap GC");
    }

    private static void testListsAndSubviews() {
        ArrayList<String> al = new ArrayList<String>();
        for (int i = 0; i < 4; i++) al.add("v" + i);
        check(al.size() == 4 && "v3".equals(al.get(3)), "al inline 4");
        al.add("v4");
        al.add("v5");
        check(al.size() == 6 && "v5".equals(al.get(5)), "al grow 6");

        List<String> sub = al.subList(1, 5);
        List<String> unmod = Collections.unmodifiableList(sub);
        List<String> nested = sub.subList(1, 3);
        churnGc();
        check(sub.size() == 4 && "v1".equals(sub.get(0)), "subList");
        check(unmod.size() == 4 && "v4".equals(unmod.get(3)), "unmodifiableList(subList)");
        check(nested.size() == 2 && "v2".equals(nested.get(0)) && "v3".equals(nested.get(1)), "nested subList");
        nested.clear();
        check(al.size() == 4 && "v4".equals(al.get(2)) && sub.size() == 2, "nested subList clear");

        // CME on subList after structural modification of root
        al.add("v6");
        try {
            sub.size();
            throw new AssertionError("FAIL: subList CME");
        } catch (ConcurrentModificationException expected) {
        }

        // GC retention of root via subList only
        List<String> detachedSub;
        {
            ArrayList<String> tmp = new ArrayList<String>();
            tmp.add("k0");
            tmp.add("k1");
            tmp.add("k2");
            detachedSub = tmp.subList(1, 3);
        }
        churnGc();
        check(detachedSub.size() == 2 && "k1".equals(detachedSub.get(0)) && "k2".equals(detachedSub.get(1)), "subList roots parent");

        ArrayDeque<String> dq = new ArrayDeque<String>();
        dq.addLast("b");
        dq.addFirst("a");
        dq.addLast("c");
        dq.addLast("d");
        dq.addLast("e");
        check("a".equals(dq.pollFirst()) && "e".equals(dq.pollLast()) && dq.size() == 3, "ArrayDeque");

        LinkedList<String> ll = new LinkedList<String>();
        for (int i = 0; i < 6; i++) ll.add("l" + i);
        check("l0".equals(ll.getFirst()) && "l5".equals(ll.getLast()) && ll.size() == 6, "LinkedList");

        // subList mutators & Collections.* ops (both from == 0 and from > 0, plus unmodifiableList(subList))
        ArrayList<String> r0 = new ArrayList<String>(Arrays.asList("a", "b", "c", "d", "e"));
        List<String> s0 = r0.subList(0, 3);
        Collections.reverse(s0);
        check(Arrays.asList("c", "b", "a", "d", "e").equals(r0), "reverse subList(0,3)");
        Collections.swap(s0, 0, 2);
        check(Arrays.asList("a", "b", "c", "d", "e").equals(r0), "swap subList(0,3)");
        Collections.rotate(s0, 1);
        check(Arrays.asList("c", "a", "b", "d", "e").equals(r0), "rotate subList(0,3)");
        Collections.shuffle(s0, new Random(12345L));
        check(s0.size() == 3 && s0.contains("a") && s0.contains("b") && s0.contains("c")
                && "d".equals(r0.get(3)) && "e".equals(r0.get(4)), "shuffle subList(0,3)");
        Collections.fill(s0, "x");
        check(Arrays.asList("x", "x", "x", "d", "e").equals(r0), "fill subList(0,3)");

        ArrayList<String> r1 = new ArrayList<String>(Arrays.asList("p", "q", "r", "s", "t"));
        List<String> s1 = r1.subList(1, 4);
        Collections.reverse(s1);
        check(Arrays.asList("p", "s", "r", "q", "t").equals(r1), "reverse subList(1,4)");
        Collections.swap(s1, 0, 1);
        check(Arrays.asList("p", "r", "s", "q", "t").equals(r1), "swap subList(1,4)");
        Collections.rotate(s1, 1);
        check(Arrays.asList("p", "q", "r", "s", "t").equals(r1), "rotate subList(1,4)");
        Collections.shuffle(s1, new Random(67890L));
        check(s1.size() == 3 && s1.contains("q") && s1.contains("r") && s1.contains("s")
                && "p".equals(r1.get(0)) && "t".equals(r1.get(4)), "shuffle subList(1,4)");
        Collections.fill(s1, "y");
        check(Arrays.asList("p", "y", "y", "y", "t").equals(r1), "fill subList(1,4)");

        // subList.remove(Object) at from == 0 and from > 0 (including absent element & outer element)
        ArrayList<String> rm = new ArrayList<String>(Arrays.asList("a", "b", "c", "d", "e"));
        List<String> rms = rm.subList(1, 4); // [b, c, d]
        check(!rms.remove("a"), "subList.remove outer elem before");
        check(!rms.remove("e"), "subList.remove outer elem after");
        check(rms.remove("c"), "subList.remove present");
        check(rms.size() == 2 && Arrays.asList("a", "b", "d", "e").equals(rm), "subList.remove result");
        List<String> rms0 = rm.subList(0, 2); // [a, b]
        check(rms0.remove("a") && rms0.size() == 1 && Arrays.asList("b", "d", "e").equals(rm), "subList(0,2).remove");

        // Collections.copy with subList dst, subList src, unmodifiableList(subList) src, and shared-root copy
        ArrayList<String> csrc = new ArrayList<String>(Arrays.asList("0", "1", "2", "3", "4"));
        List<String> csrcSub = csrc.subList(1, 4); // [1, 2, 3]
        List<String> csrcUnmod = Collections.unmodifiableList(csrcSub);
        ArrayList<String> cdst = new ArrayList<String>(Arrays.asList("a", "b", "c", "d", "e"));
        Collections.copy(cdst.subList(1, 4), csrcSub);
        check(Arrays.asList("a", "1", "2", "3", "e").equals(cdst), "copy subList -> subList");
        ArrayList<String> cdst2 = new ArrayList<String>(Arrays.asList("u", "v", "w", "z"));
        Collections.copy(cdst2, csrcUnmod);
        check(Arrays.asList("1", "2", "3", "z").equals(cdst2), "copy unmodifiableList(subList) -> list");
        List<String> syncRoot = Collections.synchronizedList(new ArrayList<String>(Arrays.asList("w", "x", "y", "z")));
        Collections.copy(syncRoot.subList(0, 2), syncRoot.subList(2, 4));
        check(Arrays.asList("y", "z", "y", "z").equals(syncRoot), "copy shared synchronized root");
    }

    private static void testMapsAndContention() throws Exception {
        // TreeMap with custom Comparator (comparator/defaults union) + SortedMap copy ctor
        Comparator<String> revCmp = new Comparator<String>() {
            public int compare(String a, String b) { return b.compareTo(a); }
        };
        TreeMap<String, Integer> tm = new TreeMap<String, Integer>(revCmp);
        tm.put("a", 1);
        tm.put("c", 3);
        tm.put("b", 2);
        churnGc();
        check("c".equals(tm.firstKey()) && "a".equals(tm.lastKey()), "TreeMap revCmp");
        SortedMap<String, Integer> sm = tm;
        TreeMap<String, Integer> tm2 = new TreeMap<String, Integer>(sm);
        check(tm2.comparator() == revCmp && "c".equals(tm2.firstKey()), "TreeMap(SortedMap)");

        TreeSet<String> ts = new TreeSet<String>(revCmp);
        ts.add("x");
        ts.add("z");
        ts.add("y");
        TreeSet<String> ts2 = new TreeSet<String>(ts);
        check("z".equals(ts2.first()) && "x".equals(ts2.last()), "TreeSet(SortedSet)");

        // Properties with defaults (comparator/defaults union)
        Properties defs = new Properties();
        defs.setProperty("host", new String(new char[] { 'd', 'e', 'f', 'h', 'o', 's', 't' }));
        defs.setProperty("port", "8080");
        Properties props = new Properties(defs);
        props.setProperty("port", "9090");
        churnGc();
        check("defhost".equals(props.getProperty("host")), "Properties default");
        check("9090".equals(props.getProperty("port")), "Properties override");

        // HashMap / LinkedHashMap / IdentityHashMap basic
        HashMap<String, Integer> hm = new HashMap<String, Integer>();
        LinkedHashMap<String, Integer> lhm = new LinkedHashMap<String, Integer>();
        for (int i = 0; i < 16; i++) {
            hm.put("k" + i, i);
            lhm.put("k" + i, i);
        }
        check(hm.size() == 16 && Integer.valueOf(7).equals(hm.get("k7")), "HashMap");
        check("k0".equals(lhm.keySet().iterator().next()), "LinkedHashMap order");

        // Multi-threaded synchronized IdentityHashMap and Hashtable contention (IdentLock as MapMutex)
        final Set<Object> idSet = Collections.synchronizedSet(
                Collections.newSetFromMap(new IdentityHashMap<Object, Boolean>()));
        final Hashtable<String, Integer> ht = new Hashtable<String, Integer>();
        final int nThreads = 4;
        final int perThread = 400;
        final Object[] keys = new Object[nThreads * perThread];
        for (int i = 0; i < keys.length; i++) keys[i] = new Object();
        final Throwable[] err = new Throwable[1];
        Thread[] threads = new Thread[nThreads];
        for (int t = 0; t < nThreads; t++) {
            final int tid = t;
            threads[t] = new Thread(new Runnable() {
                public void run() {
                    try {
                        int base = tid * perThread;
                        for (int i = 0; i < perThread; i++) {
                            idSet.add(keys[base + i]);
                            ht.put("t" + tid + "_" + i, base + i);
                        }
                    } catch (Throwable ex) {
                        err[0] = ex;
                    }
                }
            });
            threads[t].start();
        }
        for (int t = 0; t < nThreads; t++) threads[t].join();
        if (err[0] != null) throw new AssertionError("contention error: " + err[0]);
        check(idSet.size() == nThreads * perThread, "IdentityHashMap contention size: " + idSet.size());
        check(ht.size() == nThreads * perThread, "Hashtable contention size: " + ht.size());
    }

    public static void main(String[] args) throws Exception {
        testSingletonLists();
        testStringBuilderAndBuffer();
        testListsAndSubviews();
        testMapsAndContention();
        System.out.println("FR8_R8_ALLOC_OPT_OK");
    }
}
