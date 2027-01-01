import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Comparator;
import java.util.LinkedList;
import java.util.List;
import java.util.ListIterator;
import java.util.Stack;
import java.util.Vector;
import java.util.concurrent.CopyOnWriteArrayList;

public final class ListVecGcTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static final class TagList extends ArrayList<String> {
        final String tag;
        TagList(String tag) { this.tag = tag; }
    }

    private static void churnGc() {
        for (int i = 0; i < 64; i++) {
            byte[] b = new byte[8192];
            if (b[0] == 1) throw new AssertionError();
        }
        System.gc();
    }

    private static void testTiersAndGcSurvival() {
        // Inline (0..4), small GC slab (5..1016), medium (1017..8192), large (>8192)
        int[] sizes = {0, 1, 2, 3, 4, 5, 8, 9, 16, 17, 100, 1016, 1017, 1024, 1025, 2048, 9000};
        for (int n : sizes) {
            ArrayList<String> al = new ArrayList<String>();
            for (int i = 0; i < n; i++) {
                al.add("v" + n + "_" + i);
            }
            if (n == 4 || n == 5 || n == 16 || n == 1024 || n == 1025 || n == 9000) {
                churnGc();
            }
            check(al.size() == n, "size " + n);
            for (int i = 0; i < n; i += (n > 200 ? 17 : 1)) {
                check(("v" + n + "_" + i).equals(al.get(i)), "get " + n + ":" + i);
            }
            if (n > 0) {
                check(("v" + n + "_" + (n - 1)).equals(al.get(n - 1)), "last " + n);
            }
        }
    }

    private static void testClearTrimEnsureRemove() {
        ArrayList<String> al = new ArrayList<String>();
        al.ensureCapacity(64);
        for (int i = 0; i < 40; i++) al.add("e" + i);
        // Clear keeps backing_ alive across GC
        al.clear();
        check(al.isEmpty(), "cleared");
        churnGc();
        for (int i = 0; i < 30; i++) al.add("r" + i);
        check(al.size() == 30 && "r29".equals(al.get(29)), "refill after clear+gc");

        // Remove down to <= 4, trimToSize back to inline, GC, re-grow
        while (al.size() > 3) al.remove(al.size() - 1);
        al.trimToSize();
        churnGc();
        check(al.equals(Arrays.asList("r0", "r1", "r2")), "after trim+gc");
        for (int i = 3; i < 20; i++) al.add("g" + i);
        churnGc();
        check(al.size() == 20 && "g19".equals(al.get(19)), "regrow after trim");
    }

    private static void testArrayDequeWrapAndGrow() {
        ArrayDeque<String> dq = new ArrayDeque<String>();
        // Fill 0..7 (cap 8), pop 5 from front, push 5 more to wrap, then grow across 8->16->32->2048
        for (int i = 0; i < 8; i++) dq.addLast("d" + i);
        for (int i = 0; i < 5; i++) check(("d" + i).equals(dq.removeFirst()), "dq pop " + i);
        for (int i = 8; i < 1200; i++) dq.addLast("d" + i);
        churnGc();
        check(dq.size() == 1195, "dq size " + dq.size());
        for (int i = 5; i < 1200; i++) {
            String got = dq.removeFirst();
            if (!("d" + i).equals(got)) throw new AssertionError("dq mismatch " + i + " got " + got);
        }
        check(dq.isEmpty(), "dq empty");

        // addFirst grow across inline->slab->medium
        ArrayDeque<String> dq2 = new ArrayDeque<String>();
        for (int i = 0; i < 1100; i++) dq2.addFirst("f" + i);
        churnGc();
        for (int i = 1099; i >= 0; i--) {
            if (!("f" + i).equals(dq2.removeFirst())) throw new AssertionError("dq2 " + i);
        }
    }

    private static void testAddAllAndSubListAndListIter() {
        ArrayList<String> a = new ArrayList<String>();
        for (int i = 0; i < 6; i++) a.add("a" + i);
        a.addAll(a); // addAll(self) across grow
        churnGc();
        check(a.size() == 12 && "a0".equals(a.get(6)) && "a5".equals(a.get(11)), "addAll self");

        ArrayList<String> b = new ArrayList<String>();
        b.addAll(a); // addAll(other)
        b.addAll(3, a); // indexed addAll
        b.addAll(0, b); // indexed addAll(self)
        churnGc();
        check(b.size() == 48, "addAll other/idx: " + b.size());

        // subList add/insert/remove/sort + parent consistency
        List<String> sub = a.subList(2, 8);
        sub.add("mid");
        sub.add(1, "mid1");
        ListIterator<String> lit = sub.listIterator(2);
        lit.add("litAdd");
        check(sub.size() == 9 && a.size() == 15, "subList grow");
        sub.sort(new Comparator<String>() {
            public int compare(String x, String y) { return x.compareTo(y); }
        });
        churnGc();
        for (int i = 1; i < sub.size(); i++) {
            check(sub.get(i - 1).compareTo(sub.get(i)) <= 0, "sub sorted");
        }
        sub.clear();
        check(a.size() == 6, "sub clear");

        // LinkedList & ArrayDeque addAll from fresh temporary list
        LinkedList<String> ll = new LinkedList<String>();
        for (int i = 0; i < 20; i++) ll.add("l" + i);
        ArrayList<String> dst = new ArrayList<String>();
        dst.addAll(ll);
        churnGc();
        check(dst.size() == 20 && "l19".equals(dst.get(19)), "ll addAll");
    }

    @SuppressWarnings("unchecked")
    private static void testVariantsCloneAndFactories() {
        ArrayList<String> orig = new ArrayList<String>();
        for (int i = 0; i < 20; i++) orig.add("o" + i);
        ArrayList<String> cloned = (ArrayList<String>) orig.clone();
        orig.set(0, "mut");
        orig.add("extra");
        churnGc();
        check(cloned.size() == 20 && "o0".equals(cloned.get(0)), "clone independent");

        TagList tl = new TagList("hello");
        for (int i = 0; i < 15; i++) tl.add("t" + i);
        TagList tc = (TagList) tl.clone();
        tl.set(0, "changed");
        churnGc();
        check("hello".equals(tc.tag) && tc.size() == 15 && "t0".equals(tc.get(0)), "subclass clone");

        CopyOnWriteArrayList<String> cow = new CopyOnWriteArrayList<String>();
        List<String> sync = Collections.synchronizedList(new ArrayList<String>());
        Vector<String> vec = new Vector<String>();
        Stack<String> st = new Stack<String>();
        for (int i = 0; i < 25; i++) {
            String v = "x" + i;
            cow.add(v);
            sync.add(v);
            vec.add(v);
            st.push(v);
        }
        churnGc();
        check(cow.size() == 25 && "x24".equals(cow.get(24)), "cow");
        check(sync.size() == 25 && "x24".equals(sync.get(24)), "sync");
        check(vec.size() == 25 && "x24".equals(vec.get(24)), "vec");
        check(st.size() == 25 && "x24".equals(st.pop()), "stack");

        List<String> nc = Collections.nCopies(50, "repeat");
        List<String> sl = Collections.singletonList("one");
        String[] raw = new String[20];
        for (int i = 0; i < 20; i++) raw[i] = "arr" + i;
        List<String> asL = Arrays.asList(raw);
        churnGc();
        check(nc.size() == 50 && "repeat".equals(nc.get(49)), "nCopies");
        check(sl.size() == 1 && "one".equals(sl.get(0)), "singletonList");
        check(asL.size() == 20 && "arr19".equals(asL.get(19)), "asList");
    }

    public static void main(String[] args) {
        testTiersAndGcSurvival();
        testClearTrimEnsureRemove();
        testArrayDequeWrapAndGrow();
        testAddAllAndSubListAndListIter();
        testVariantsCloneAndFactories();
        System.out.println("LIST_VEC_GC_OK");
    }
}
