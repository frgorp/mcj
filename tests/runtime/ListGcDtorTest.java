import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Comparator;
import java.util.ConcurrentModificationException;
import java.util.HashMap;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.LinkedList;
import java.util.List;
import java.util.ListIterator;
import java.util.Map;
import java.util.NoSuchElementException;
import java.util.PriorityQueue;
import java.util.Set;
import java.util.Stack;
import java.util.TreeSet;
import java.util.Vector;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ConcurrentLinkedDeque;
import java.util.concurrent.ConcurrentLinkedQueue;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.CopyOnWriteArraySet;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.BiConsumer;
import java.util.function.BiFunction;
import java.util.function.Function;
import java.util.function.Predicate;
import java.util.stream.Collectors;
import java.util.stream.IntStream;
import java.util.stream.LongStream;
import java.util.stream.Stream;

public final class ListGcDtorTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static void testInitCapacities() {
        int[] caps = {0, 1, 4, 5, 8, 10, 16, 17, 32, 100};
        for (int c : caps) {
            ArrayList<String> al = new ArrayList<String>(c);
            check(al.isEmpty(), "al empty " + c);
            al.add("a");
            al.add("b");
            check(al.size() == 2 && "b".equals(al.get(1)), "al small " + c);
            for (int i = 2; i < c + 5; i++) al.add("v" + i);
            check(al.size() == c + 5, "al grown " + c);

            ArrayDeque<String> ad = new ArrayDeque<String>(c);
            ad.addFirst("x");
            ad.addLast("y");
            check(ad.size() == 2 && "x".equals(ad.peekFirst()) && "y".equals(ad.peekLast()), "ad " + c);

            Vector<String> vec = new Vector<String>(c);
            check(vec.capacity() >= c, "vec cap " + c + " got " + vec.capacity());
        }
        Stack<Integer> st = new Stack<Integer>();
        st.push(7);
        check(st.pop().intValue() == 7, "stack");

        boolean threw = false;
        try {
            new ArrayList<Object>(-1);
        } catch (IllegalArgumentException e) {
            threw = true;
        }
        check(threw, "al neg cap");
    }

    private static void testConcurrentMapIteratorsAndSnapshots() {
        ConcurrentHashMap<String, Integer> empty = new ConcurrentHashMap<String, Integer>();
        check(!empty.keySet().iterator().hasNext(), "empty chm keys");
        check(!empty.entrySet().iterator().hasNext(), "empty chm entries");
        check(!empty.values().iterator().hasNext(), "empty chm vals");
        check(!ConcurrentHashMap.newKeySet().iterator().hasNext(), "empty keyset");
        check(empty.equals(new HashMap<String, Integer>()), "empty eq");

        int[] sizes = {1, 4, 16, 128, 1016, 1017, 1100};
        for (int n : sizes) {
            ConcurrentHashMap<String, Integer> m = new ConcurrentHashMap<String, Integer>();
            HashMap<String, Integer> ref = new HashMap<String, Integer>();
            for (int i = 0; i < n; i++) {
                String k = "k" + i;
                m.put(k, Integer.valueOf(i));
                ref.put(k, Integer.valueOf(i));
            }
            check(m.equals(ref) && ref.equals(m), "chm eq " + n);

            int kcnt = 0;
            for (String k : m.keySet()) {
                check(k != null && ref.containsKey(k), "chm key " + n);
                kcnt++;
            }
            check(kcnt == n, "chm kcnt " + n);

            int vsum = 0;
            for (Integer v : m.values()) {
                vsum += v.intValue();
            }
            check(vsum == n * (n - 1) / 2, "chm vsum " + n);

            int ecnt = 0;
            for (Map.Entry<String, Integer> e : m.entrySet()) {
                check(ref.get(e.getKey()).equals(e.getValue()), "chm entry " + n);
                ecnt++;
            }
            check(ecnt == n, "chm ecnt " + n);

            final int[] fsum = {0};
            m.forEach(new BiConsumer<String, Integer>() {
                public void accept(String k, Integer v) { fsum[0] += v.intValue(); }
            });
            check(fsum[0] == n * (n - 1) / 2, "chm forEach " + n);

            HashMap<String, Integer> copy = new HashMap<String, Integer>();
            copy.putAll(m);
            check(copy.equals(ref), "putAll " + n);

            m.replaceAll(new BiFunction<String, Integer, Integer>() {
                public Integer apply(String k, Integer v) { return Integer.valueOf(v.intValue() + 1); }
            });
            check(m.get("k0").intValue() == 1 && m.get("k" + (n - 1)).intValue() == n, "replaceAll " + n);
        }

        // Iterator.remove on keySet, values, entrySet of synchronizedMap & CHM
        Map<String, Integer> sm = Collections.synchronizedMap(new LinkedHashMap<String, Integer>());
        for (int i = 0; i < 10; i++) sm.put("s" + i, Integer.valueOf(i));
        Iterator<Integer> vit = sm.values().iterator();
        while (vit.hasNext()) {
            if ((vit.next().intValue() & 1) == 0) vit.remove();
        }
        check(sm.size() == 5 && !sm.containsKey("s0") && sm.containsKey("s1"), "syncMap vals remove");

        ConcurrentHashMap<String, Integer> cm = new ConcurrentHashMap<String, Integer>();
        for (int i = 0; i < 10; i++) cm.put("c" + i, Integer.valueOf(i));
        Iterator<Map.Entry<String, Integer>> eit = cm.entrySet().iterator();
        while (eit.hasNext()) {
            if (eit.next().getValue().intValue() < 5) eit.remove();
        }
        check(cm.size() == 5 && cm.containsKey("c5") && !cm.containsKey("c4"), "chm entry remove");

        Set<String> ks = ConcurrentHashMap.newKeySet();
        for (int i = 0; i < 1050; i++) ks.add("n" + i);
        int cnt = 0;
        for (String s : ks) { if (s != null) cnt++; }
        check(cnt == 1050, "chm newKeySet 1050");
    }

    private static void testListAndQueueIterators() {
        List<String> syncEmpty = Collections.synchronizedList(new ArrayList<String>());
        check(!syncEmpty.iterator().hasNext(), "syncEmpty it");
        check(!syncEmpty.listIterator().hasNext(), "syncEmpty lit");

        List<String> syncList = Collections.synchronizedList(new ArrayList<String>());
        for (int i = 0; i < 12; i++) syncList.add("x" + i);
        ListIterator<String> lit = syncList.listIterator(3);
        check(lit.hasPrevious() && lit.hasNext(), "sync lit mid");
        check("x3".equals(lit.next()) && "x3".equals(lit.previous()), "sync lit fwd/bwd");

        CopyOnWriteArrayList<String> cow = new CopyOnWriteArrayList<String>();
        check(!cow.iterator().hasNext(), "cow empty");
        cow.add("a"); cow.add("b"); cow.add("c");
        Iterator<String> cowIt = cow.iterator();
        cow.add("d");
        List<String> seen = new ArrayList<String>();
        while (cowIt.hasNext()) seen.add(cowIt.next());
        check(seen.equals(Arrays.asList("a", "b", "c")), "cow snapshot");

        CopyOnWriteArraySet<String> cows = new CopyOnWriteArraySet<String>();
        cows.add("p"); cows.add("q");
        check(cows.size() == 2, "cow set");

        ConcurrentLinkedQueue<Integer> clq = new ConcurrentLinkedQueue<Integer>();
        ConcurrentLinkedDeque<Integer> cld = new ConcurrentLinkedDeque<Integer>();
        for (int i = 0; i < 8; i++) { clq.add(Integer.valueOf(i)); cld.add(Integer.valueOf(i)); }
        int qcnt = 0;
        for (Integer v : clq) qcnt += v.intValue();
        check(qcnt == 28, "clq it");
        Iterator<Integer> dit = cld.descendingIterator();
        int last = 8;
        while (dit.hasNext()) {
            int cur = dit.next().intValue();
            check(cur == last - 1, "cld desc");
            last = cur;
        }
        check(last == 0, "cld desc end");

        // PriorityQueue empty CME and remove
        PriorityQueue<Integer> pq = new PriorityQueue<Integer>();
        Iterator<Integer> pqEmptyIt = pq.iterator();
        pq.add(Integer.valueOf(3));
        pq.add(Integer.valueOf(1));
        pq.add(Integer.valueOf(2));
        boolean cme = false;
        try { pqEmptyIt.next(); } catch (ConcurrentModificationException e) { cme = true; }
        catch (NoSuchElementException e) { cme = true; }
        check(cme, "pq empty it after mod");
        Iterator<Integer> pqIt = pq.iterator();
        while (pqIt.hasNext()) {
            if (pqIt.next().intValue() == 2) pqIt.remove();
        }
        check(pq.size() == 2 && !pq.contains(Integer.valueOf(2)), "pq remove");

        // Descending iterators on TreeSet, ArrayDeque, LinkedList
        TreeSet<Integer> ts = new TreeSet<Integer>();
        ArrayDeque<Integer> ad = new ArrayDeque<Integer>();
        LinkedList<Integer> ll = new LinkedList<Integer>();
        for (int i = 0; i < 1030; i++) {
            ts.add(Integer.valueOf(i));
            ad.addLast(Integer.valueOf(i));
            ll.addLast(Integer.valueOf(i));
        }
        Iterator<Integer> tsD = ts.descendingIterator();
        Iterator<Integer> adD = ad.descendingIterator();
        Iterator<Integer> llD = ll.descendingIterator();
        for (int i = 1029; i >= 0; i--) {
            check(tsD.next().intValue() == i, "ts desc " + i);
            check(adD.next().intValue() == i, "ad desc " + i);
            check(llD.next().intValue() == i, "ll desc " + i);
        }
    }

    private static void testStreams() {
        check(Stream.empty().count() == 0, "stream empty");
        check(!Stream.empty().iterator().hasNext(), "stream empty it");
        check(Stream.of("solo").count() == 1, "stream of 1");
        check(Stream.of(new String[] {"a", "b", "c"}).collect(Collectors.joining(",")).equals("a,b,c"), "stream of arr");
        check(Stream.concat(Stream.of("a"), Stream.of("b")).collect(Collectors.toList()).equals(Arrays.asList("a", "b")), "concat");

        final List<Integer> closed = new ArrayList<Integer>();
        Stream<Integer> s = Arrays.asList(5, 3, 1, 4, 2, 3).stream()
            .filter(new Predicate<Integer>() { public boolean test(Integer x) { return x.intValue() > 1; } })
            .distinct()
            .map(new Function<Integer, Integer>() { public Integer apply(Integer x) { return Integer.valueOf(x.intValue() * 10); } })
            .sorted()
            .skip(1)
            .limit(3)
            .onClose(new Runnable() { public void run() { closed.add(Integer.valueOf(1)); } })
            .onClose(new Runnable() { public void run() { closed.add(Integer.valueOf(2)); } });
        List<Integer> res = s.collect(Collectors.toList());
        check(res.equals(Arrays.asList(30, 40, 50)), "stream pipe: " + res);
        s.close();
        s.close(); // second close must not re-run handlers
        check(closed.equals(Arrays.asList(1, 2)), "stream close once: " + closed);

        // sorted(Comparator) preserves upstream close handlers and allows chaining its own
        final int[] c2 = {0};
        Stream<String> base = Stream.of(new String[] {"b", "a", "c"})
            .onClose(new Runnable() { public void run() { c2[0] += 1; } });
        Stream<String> rev = base.sorted(new Comparator<String>() {
            public int compare(String x, String y) { return y.compareTo(x); }
        }).onClose(new Runnable() { public void run() { c2[0] += 100; } });
        check(rev.collect(Collectors.toList()).equals(Arrays.asList("c", "b", "a")), "sorted cmp");
        rev.close();
        rev.close();
        check(c2[0] == 101, "sorted cmp close handlers: " + c2[0]);

        // flatMap, groupingBy, partitioningBy, IntStream/LongStream boxed & mapToObj, large >1016
        List<Integer> flat = Arrays.asList(1, 2, 3).stream().flatMap(new Function<Integer, Stream<Integer>>() {
            public Stream<Integer> apply(Integer x) {
                return Stream.of(new Integer[] { x, Integer.valueOf(-x.intValue()) });
            }
        }).collect(Collectors.toList());
        check(flat.size() == 6, "flatMap");

        List<Integer> big = IntStream.range(0, 1050).boxed().collect(Collectors.toList());
        check(big.size() == 1050 && big.get(1049).intValue() == 1049, "intstream boxed 1050");
        List<Long> bigL = LongStream.range(0, 20).boxed().collect(Collectors.toList());
        check(bigL.size() == 20 && bigL.get(19).longValue() == 19L, "longstream boxed");

        Map<Integer, Long> grp = IntStream.range(0, 50).boxed().collect(
            Collectors.groupingBy(new Function<Integer, Integer>() {
                public Integer apply(Integer x) { return Integer.valueOf(x.intValue() % 5); }
            }, Collectors.counting()));
        check(grp.size() == 5 && grp.get(Integer.valueOf(0)).longValue() == 10L, "groupingBy");

        // Stream.iterator survives GC after stream ref dropped
        Iterator<String> sit = Arrays.asList("m", "n", "o").stream().iterator();
        for (int i = 0; i < 200; i++) {
            byte[] junk = new byte[4096];
            if (junk[0] == 1) throw new AssertionError();
        }
        System.gc();
        check("m".equals(sit.next()) && "n".equals(sit.next()) && "o".equals(sit.next()) && !sit.hasNext(), "stream it gc");
    }

    private static void testConcurrentStress() throws Exception {
        final ConcurrentHashMap<Integer, String> m = new ConcurrentHashMap<Integer, String>();
        final CountDownLatch start = new CountDownLatch(1);
        final CountDownLatch done = new CountDownLatch(4);
        final AtomicReference<Throwable> err = new AtomicReference<Throwable>();
        final AtomicInteger iterOps = new AtomicInteger(0);
        for (int t = 0; t < 4; t++) {
            final int tid = t;
            new Thread(new Runnable() {
                public void run() {
                    try {
                        start.await();
                        for (int r = 0; r < 250; r++) {
                            int base = tid * 1000 + r;
                            m.put(Integer.valueOf(base), "v" + base);
                            if ((r & 3) == 0) {
                                for (Map.Entry<Integer, String> e : m.entrySet()) {
                                    if (e.getKey() == null || e.getValue() == null) {
                                        throw new AssertionError("null entry");
                                    }
                                    iterOps.incrementAndGet();
                                }
                            } else if ((r & 3) == 1) {
                                for (Integer k : m.keySet()) {
                                    if (k == null) throw new AssertionError("null key");
                                }
                            } else if ((r & 3) == 2) {
                                for (String v : m.values()) {
                                    if (v == null) throw new AssertionError("null val");
                                }
                            } else {
                                m.remove(Integer.valueOf(base));
                            }
                        }
                    } catch (Throwable t1) {
                        err.compareAndSet(null, t1);
                    } finally {
                        done.countDown();
                    }
                }
            }).start();
        }
        start.countDown();
        done.await();
        if (err.get() != null) throw new AssertionError("mt err: " + err.get());
        check(iterOps.get() > 0 && m.size() > 0, "mt ops");
    }

    public static void main(String[] args) throws Exception {
        testInitCapacities();
        testConcurrentMapIteratorsAndSnapshots();
        testListAndQueueIterators();
        testStreams();
        testConcurrentStress();
        System.out.println("LIST_GC_DTOR_OK");
    }
}
