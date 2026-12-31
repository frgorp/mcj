import java.util.AbstractList;
import java.util.AbstractSequentialList;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.LinkedList;
import java.util.List;
import java.util.ListIterator;
import java.util.NoSuchElementException;

// Regression test for FR-35: List dispatch for AbstractSequentialList subclasses
// (Guava LinkedListMultimap$1 / ValuesImpl in R8, which only implement size() and
// listIterator(int)), custom AbstractList subclasses, covariant get(int) bridges,
// List sub-interfaces, and builtin/wrapper Lists.
public final class ListDispatchTest {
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

    // Minimal AbstractSequentialList implementing ONLY size() and listIterator(int),
    // backed by a custom ListIterator (like Guava LinkedListMultimap$1 + ValueForKeyIterator).
    private static final class SeqList<E> extends AbstractSequentialList<E> {
        private final ArrayList<E> backing = new ArrayList<>();

        SeqList(List<E> init) {
            backing.addAll(init);
        }

        @Override
        public int size() {
            return backing.size();
        }

        @Override
        public ListIterator<E> listIterator(final int index) {
            if (index < 0 || index > backing.size()) {
                throw new IndexOutOfBoundsException("Index: " + index);
            }
            return new ListIterator<E>() {
                int cursor = index;
                int lastRet = -1;

                @Override
                public boolean hasNext() {
                    return cursor < backing.size();
                }

                @Override
                public E next() {
                    if (cursor >= backing.size()) throw new NoSuchElementException();
                    lastRet = cursor;
                    return backing.get(cursor++);
                }

                @Override
                public boolean hasPrevious() {
                    return cursor > 0;
                }

                @Override
                public E previous() {
                    if (cursor <= 0) throw new NoSuchElementException();
                    lastRet = --cursor;
                    return backing.get(cursor);
                }

                @Override
                public int nextIndex() {
                    return cursor;
                }

                @Override
                public int previousIndex() {
                    return cursor - 1;
                }

                @Override
                public void remove() {
                    if (lastRet < 0) throw new IllegalStateException();
                    backing.remove(lastRet);
                    if (lastRet < cursor) cursor--;
                    lastRet = -1;
                }

                @Override
                public void set(E e) {
                    if (lastRet < 0) throw new IllegalStateException();
                    backing.set(lastRet, e);
                }

                @Override
                public void add(E e) {
                    backing.add(cursor++, e);
                    lastRet = -1;
                }
            };
        }
    }

    // Custom AbstractSequentialList whose listIterator(int) throws NoSuchElementException
    // on out-of-range index to verify AbstractSequentialList translates NSEE -> IOOBE.
    private static final class NseeSeqList extends AbstractSequentialList<String> {
        @Override
        public int size() {
            return 1;
        }

        @Override
        public ListIterator<String> listIterator(int index) {
            return new ListIterator<String>() {
                int c = index;
                public boolean hasNext() { return c == 0; }
                public String next() { if (c != 0) throw new NoSuchElementException(); c++; return "only"; }
                public boolean hasPrevious() { return false; }
                public String previous() { throw new NoSuchElementException(); }
                public int nextIndex() { return c; }
                public int previousIndex() { return c - 1; }
                public void remove() { throw new UnsupportedOperationException(); }
                public void set(String s) { throw new UnsupportedOperationException(); }
                public void add(String s) { throw new UnsupportedOperationException(); }
            };
        }
    }

    // Custom AbstractList with covariant get(int) -> String (synthetic bridge get(int) -> Object)
    // and subList override (only called via List interface so RTA must retain both).
    private static final class CustomStrList extends AbstractList<String> {
        private final String[] data;
        private final int off;
        private final int len;

        CustomStrList(String[] data, int off, int len) {
            this.data = data;
            this.off = off;
            this.len = len;
        }

        @Override
        public String get(int index) {
            if (index < 0 || index >= len) throw new IndexOutOfBoundsException("idx=" + index);
            return data[off + index];
        }

        @Override
        public int size() {
            return len;
        }

        @Override
        public List<String> subList(int fromIndex, int toIndex) {
            return new CustomStrList(data, off + fromIndex, toIndex - fromIndex);
        }
    }

    // List sub-interface
    private interface TaggedList<E> extends List<E> {
        String tag();
    }

    private static final class TaggedSeqList<E> extends AbstractSequentialList<E> implements TaggedList<E> {
        private final LinkedList<E> inner;

        TaggedSeqList(List<E> init) {
            this.inner = new LinkedList<>(init);
        }

        @Override
        public String tag() {
            return "tagged";
        }

        @Override
        public int size() {
            return inner.size();
        }

        @Override
        public ListIterator<E> listIterator(int index) {
            return inner.listIterator(index);
        }
    }

    // Never call CustomStrList.get directly so RTA must retain via kRuntimeHooks.
    private static List<String> makeHiddenCustom() {
        return new CustomStrList(new String[]{"alpha", "beta", "gamma", "delta"}, 0, 4);
    }

    private static void testAbstractSequentialList() {
        List<String> seq = new SeqList<>(Arrays.asList("a", "b", "c"));
        checkEq(seq.size(), 3, "seq size");
        checkEq(seq.get(0), "a", "seq get(0)");
        checkEq(seq.get(1), "b", "seq get(1)");
        checkEq(seq.get(2), "c", "seq get(2)");

        // toString, hashCode, equals, iterator, forEach, toArray, contains, indexOf
        checkEq(seq.toString(), "[a, b, c]", "seq toString");
        List<String> ref = Arrays.asList("a", "b", "c");
        checkEq(seq.hashCode(), ref.hashCode(), "seq hashCode");
        check(seq.equals(ref), "seq equals ref");
        check(ref.equals(seq), "ref equals seq");
        check(seq.contains("b") && !seq.contains("z"), "seq contains");
        checkEq(seq.indexOf("c"), 2, "seq indexOf");
        checkEq(seq.lastIndexOf("a"), 0, "seq lastIndexOf");
        checkEq(Arrays.toString(seq.toArray()), "[a, b, c]", "seq toArray");

        // Collections.binarySearch & unmodifiableList
        checkEq(Collections.binarySearch(seq, "b"), 1, "seq binarySearch");
        checkEq(Collections.unmodifiableList(seq).toString(), "[a, b, c]", "seq unmodifiableList");

        // Mutations: set, add(int, E), add(E), addAll(int, Collection), remove(int), replaceAll, clear
        checkEq(seq.set(1, "B"), "b", "seq set");
        checkEq(seq.toString(), "[a, B, c]", "seq after set");
        seq.add(1, "x");
        checkEq(seq.toString(), "[a, x, B, c]", "seq after add(1, x)");
        check(seq.add("d"), "seq add(d)");
        checkEq(seq.toString(), "[a, x, B, c, d]", "seq after add(d)");
        check(seq.addAll(2, Arrays.asList("p", "q")), "seq addAll(2, [p,q])");
        checkEq(seq.toString(), "[a, x, p, q, B, c, d]", "seq after addAll");
        checkEq(seq.remove(3), "q", "seq remove(3)");
        checkEq(seq.toString(), "[a, x, p, B, c, d]", "seq after remove");

        seq.replaceAll(new java.util.function.UnaryOperator<String>() {
            public String apply(String s) { return s.toUpperCase(); }
        });
        checkEq(seq.toString(), "[A, X, P, B, C, D]", "seq replaceAll");

        seq.clear();
        checkEq(seq.size(), 0, "seq after clear");
        check(seq.isEmpty(), "seq isEmpty");
        checkEq(seq.toString(), "[]", "seq empty toString");

        // Out-of-bounds: IOOBE (including NSEE -> IOOBE translation at index == size)
        List<String> nsee = new NseeSeqList();
        checkEq(nsee.get(0), "only", "nsee get(0)");
        boolean gotIoobe = false;
        try {
            nsee.get(1);
        } catch (IndexOutOfBoundsException expected) {
            gotIoobe = true;
        }
        check(gotIoobe, "AbstractSequentialList translates NSEE -> IOOBE on get(size)");

        boolean addAllIoobe = false;
        try {
            new SeqList<>(Arrays.asList("a")).addAll(5, Collections.<String>emptyList());
        } catch (IndexOutOfBoundsException expected) {
            addAllIoobe = true;
        }
        check(addAllIoobe, "AbstractSequentialList addAll validates index even when empty");
    }

    private static void testAbstractListAndWrappers() {
        List<String> hidden = makeHiddenCustom();
        checkEq(hidden.size(), 4, "hidden size");
        checkEq(hidden.get(2), "gamma", "hidden get(2) via bridge");
        checkEq(hidden.toString(), "[alpha, beta, gamma, delta]", "hidden toString");
        checkEq(Collections.binarySearch(hidden, "beta"), 1, "hidden binarySearch");
        List<String> sub = hidden.subList(1, 3);
        checkEq(sub.size(), 2, "hidden subList size");
        checkEq(sub.get(1), "gamma", "hidden subList get(1)");

        List<String> tagged = new TaggedSeqList<>(Arrays.asList("one", "two"));
        checkEq(tagged.get(1), "two", "tagged seq get(1)");
        checkEq(tagged.toString(), "[one, two]", "tagged seq toString");

        // Builtin / wrapper lists
        checkEq(Collections.singletonList("s").get(0), "s", "singletonList");
        checkEq(Collections.nCopies(2, "n").get(1), "n", "nCopies");
        checkEq(Arrays.asList("x", "y").get(1), "y", "Arrays.asList");
        checkEq(List.of("u", "v", "w").get(2), "w", "List.of");
        checkEq(Collections.unmodifiableList(Arrays.asList("k", "m")).get(0), "k", "unmodifiableList");
        checkEq(Collections.synchronizedList(new ArrayList<>(Arrays.asList("a", "b"))).get(1), "b", "synchronizedList");

        // Unimplemented set/add/remove on read-only AbstractList still throws UOE
        boolean setUoe = false;
        try {
            hidden.set(0, "z");
        } catch (UnsupportedOperationException expected) {
            setUoe = true;
        }
        check(setUoe, "read-only AbstractList set throws UOE");
    }

    public static void main(String[] argv) {
        testAbstractSequentialList();
        testAbstractListAndWrappers();
        System.out.println("LIST_DISPATCH_OK");
    }
}
