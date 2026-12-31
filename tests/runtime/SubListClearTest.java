import java.util.AbstractList;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.ConcurrentModificationException;
import java.util.LinkedList;
import java.util.List;

// Regression test for FR-24: List.subList(from, to).clear() (rt_Collection_clear / rt_AbstractList_clear).
public final class SubListClearTest {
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

    private static void testPositions() {
        // Front
        List<String> front = new ArrayList<>(Arrays.asList("a", "b", "c", "d", "e"));
        List<String> fs = front.subList(0, 2);
        fs.clear();
        checkEq(fs, "[]", "front sub");
        checkEq(front, "[c, d, e]", "front root");

        // Middle
        List<String> mid = new ArrayList<>(Arrays.asList("a", "b", "c", "d", "e"));
        List<String> ms = mid.subList(1, 4);
        ms.clear();
        checkEq(ms, "[]", "mid sub");
        checkEq(mid, "[a, e]", "mid root");
        // Mutating cleared subList inserts at original offset
        ms.add("X");
        checkEq(ms, "[X]", "mid sub after add");
        checkEq(mid, "[a, X, e]", "mid root after add");

        // Back
        List<String> back = new ArrayList<>(Arrays.asList("a", "b", "c", "d", "e"));
        List<String> bs = back.subList(3, 5);
        bs.clear();
        checkEq(bs, "[]", "back sub");
        checkEq(back, "[a, b, c]", "back root");

        // Full
        List<String> full = new ArrayList<>(Arrays.asList("a", "b", "c"));
        List<String> all = full.subList(0, 3);
        all.clear();
        checkEq(all, "[]", "full sub");
        checkEq(full, "[]", "full root");

        // Empty (ArrayList & LinkedList)
        List<String> ea = new ArrayList<>(Arrays.asList("a", "b", "c"));
        List<String> eaSub = ea.subList(1, 1);
        eaSub.clear();
        checkEq(eaSub.size(), 0, "empty sub size");
        checkEq(ea, "[a, b, c]", "empty ArrayList root");

        List<String> el = new LinkedList<>(Arrays.asList("a", "b", "c"));
        List<String> elSib = el.subList(0, 1);
        el.subList(1, 1).clear();
        checkEq(elSib.size(), 1, "empty LinkedList sibling unaffected");
        checkEq(el, "[a, b, c]", "empty LinkedList root");

        // Via AbstractList.clear()
        List<String> abs = new ArrayList<>(Arrays.asList("a", "b", "c", "d"));
        AbstractList<String> absSub = (AbstractList<String>) abs.subList(1, 3);
        absSub.clear();
        checkEq(absSub, "[]", "AbstractList sub");
        checkEq(abs, "[a, d]", "AbstractList root");
    }

    private static void testNested() {
        List<Integer> root = new ArrayList<>(Arrays.asList(0, 1, 2, 3, 4, 5, 6));
        List<Integer> outer = root.subList(1, 6);  // [1, 2, 3, 4, 5]
        List<Integer> inner = outer.subList(1, 4); // [2, 3, 4]
        List<Integer> leaf = inner.subList(1, 2);  // [3]
        List<Integer> sibling = root.subList(0, 1);

        leaf.clear();
        checkEq(leaf.size(), 0, "leaf size after clear");
        checkEq(inner.size(), 2, "inner size after leaf clear");
        checkEq(outer.size(), 4, "outer size after leaf clear");
        checkEq(root.size(), 6, "root size after leaf clear");
        checkEq(inner, "[2, 4]", "inner after leaf clear");
        checkEq(outer, "[1, 2, 4, 5]", "outer after leaf clear");
        checkEq(root, "[0, 1, 2, 4, 5, 6]", "root after leaf clear");

        // Sibling subList must detect concurrent modification
        boolean sibCme = false;
        try {
            sibling.size();
        } catch (ConcurrentModificationException expected) {
            sibCme = true;
        }
        check(sibCme, "sibling subList should throw CME");

        // Clear inner; outer and root stay consistent and usable
        inner.clear();
        checkEq(inner.size(), 0, "inner size after clear");
        checkEq(outer.size(), 2, "outer size after inner clear");
        checkEq(outer, "[1, 5]", "outer after inner clear");
        checkEq(root, "[0, 1, 5, 6]", "root after inner clear");

        // Empty nested clear still leaves outer/root valid
        inner.clear();
        checkEq(outer, "[1, 5]", "outer after empty inner clear");
    }

    private static void testConcurrentModification() {
        // Non-empty subList after external root add
        List<String> l1 = new ArrayList<>(Arrays.asList("a", "b", "c"));
        List<String> s1 = l1.subList(1, 3);
        l1.add("d");
        boolean cme1 = false;
        try {
            s1.clear();
        } catch (ConcurrentModificationException expected) {
            cme1 = true;
        }
        check(cme1, "non-empty subList.clear() after root.add should throw CME");
        checkEq(l1, "[a, b, c, d]", "root unchanged on CME");

        // Empty subList after external root add
        List<String> l2 = new ArrayList<>(Arrays.asList("a", "b", "c"));
        List<String> s2 = l2.subList(1, 1);
        l2.add("d");
        boolean cme2 = false;
        try {
            s2.clear();
        } catch (ConcurrentModificationException expected) {
            cme2 = true;
        }
        check(cme2, "empty subList.clear() after root.add should throw CME");

        // ArrayList empty subList.clear() bumps modCount on sibling (matches OpenJDK ArrayList$SubList)
        List<String> l3 = new ArrayList<>(Arrays.asList("a", "b", "c"));
        List<String> sib3 = l3.subList(0, 1);
        l3.subList(1, 1).clear();
        boolean cme3 = false;
        try {
            sib3.size();
        } catch (ConcurrentModificationException expected) {
            cme3 = true;
        }
        check(cme3, "ArrayList empty subList.clear() should invalidate sibling");
    }

    private static void testUnmodifiable() {
        List<String> base = new ArrayList<>(Arrays.asList("a", "b", "c", "d"));
        List<String> wrapSub = Collections.unmodifiableList(base.subList(1, 3));
        boolean uoe1 = false;
        try {
            wrapSub.clear();
        } catch (UnsupportedOperationException expected) {
            uoe1 = true;
        }
        check(uoe1, "unmodifiableList(subList).clear() should throw UOE");
        checkEq(base, "[a, b, c, d]", "base unchanged after wrapSub.clear()");

        List<String> subOfWrap = Collections.unmodifiableList(base).subList(1, 3);
        boolean uoe2 = false;
        try {
            subOfWrap.clear();
        } catch (UnsupportedOperationException expected) {
            uoe2 = true;
        }
        check(uoe2, "unmodifiableList(base).subList().clear() should throw UOE");
        checkEq(base, "[a, b, c, d]", "base unchanged after subOfWrap.clear()");

        // UOE takes precedence even if base was structurally modified
        base.add("e");
        boolean uoe3 = false;
        try {
            wrapSub.clear();
        } catch (UnsupportedOperationException expected) {
            uoe3 = true;
        }
        check(uoe3, "unmodifiableList(subList).clear() throws UOE even after root mod");
    }

    private static void testCustomD8ArgStripping() {
        List<String> args = new ArrayList<>(Arrays.asList(
            "--min-api", "26",
            "--desugar-dependencies", "/out/foo.desugardeps",
            "--output", "/out/classes.dex",
            "--file-tmp-prefix", "/tmp/d8-",
            "input.jar"
        ));
        for (String flag : new String[]{"--desugar-dependencies", "--file-tmp-prefix"}) {
            int idx = args.indexOf(flag);
            check(idx >= 0 && idx + 1 < args.size(), "expected flag " + flag);
            args.subList(idx, idx + 2).clear();
        }
        checkEq(args, "[--min-api, 26, --output, /out/classes.dex, input.jar]", "CustomD8 stripped args");

        // LinkedList backing too (common in CLI utilities)
        List<String> ll = new LinkedList<>(Arrays.asList("--a", "1", "--b", "2", "--c"));
        ll.subList(1, 4).clear();
        checkEq(ll, "[--a, --c]", "LinkedList subList.clear()");
    }

    public static void main(String[] argv) {
        testPositions();
        testNested();
        testConcurrentModification();
        testUnmodifiable();
        testCustomD8ArgStripping();
        System.out.println("SUBLIST_CLEAR_OK");
    }
}
