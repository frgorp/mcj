import java.io.Serializable;
import java.util.*;
import java.util.concurrent.CopyOnWriteArraySet;

public class CopyOnWriteArraySetTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) throws Exception {
        // Hierarchy & interfaces
        CopyOnWriteArraySet<String> s = new CopyOnWriteArraySet<>();
        check(s instanceof AbstractSet, "AbstractSet");
        check(s instanceof AbstractCollection, "AbstractCollection");
        check(s instanceof Set, "Set");
        check(s instanceof Collection, "Collection");
        check(s instanceof Iterable, "Iterable");
        check(s instanceof Serializable, "Serializable");
        check(!(s instanceof Cloneable), "!Cloneable");
        check(s.isEmpty() && s.size() == 0, "empty");

        // Null collection ctor throws NPE
        boolean threwNpe = false;
        try {
            new CopyOnWriteArraySet<String>(null);
        } catch (NullPointerException e) {
            threwNpe = true;
        }
        check(threwNpe, "null ctor NPE");

        // Basic ops, deduplication, insertion order, null element
        check(s.add("b"), "add b");
        check(s.add("a"), "add a");
        check(!s.add("b"), "dup b");
        check(s.add(null), "add null");
        check(!s.add(null), "dup null");
        check(s.add("c"), "add c");
        check(s.size() == 4, "size 4");
        check(s.contains("a") && s.contains(null) && !s.contains("z"), "contains");
        check(Arrays.asList("b", "a", null, "c").equals(new ArrayList<>(s)), "insertion order");

        // Collection constructor deduplicates and preserves order
        CopyOnWriteArraySet<String> s2 = new CopyOnWriteArraySet<>(Arrays.asList("b", "a", "b", null, "c", "a"));
        check(s.equals(s2) && s2.equals(s), "equals");
        check(s.hashCode() == s2.hashCode(), "hashCode");

        // Snapshot iterator: mutating set during iteration doesn't throw CME or affect snapshot
        Iterator<String> it = s.iterator();
        boolean uoeBeforeNext = false;
        try {
            it.remove();
        } catch (UnsupportedOperationException e) {
            uoeBeforeNext = true;
        }
        check(uoeBeforeNext, "iterator.remove before next UOE");

        List<String> seen = new ArrayList<>();
        boolean uoeAfterNext = false;
        while (it.hasNext()) {
            String cur = it.next();
            seen.add(cur);
            if ("b".equals(cur)) {
                s.add("d");
                s.remove("c");
                try {
                    it.remove();
                } catch (UnsupportedOperationException e) {
                    uoeAfterNext = true;
                }
            }
        }
        check(uoeAfterNext, "iterator.remove after next UOE");
        check(Arrays.asList("b", "a", null, "c").equals(seen), "snapshot unaffected: " + seen);
        check(Arrays.asList("b", "a", null, "d").equals(new ArrayList<>(s)), "mutations applied: " + s);

        // Bulk ops: removeIf, removeAll, retainAll, addAll, toArray, stream, forEach
        check(s.removeIf(x -> x == null || x.equals("a")), "removeIf");
        check(Arrays.asList("b", "d").equals(new ArrayList<>(s)), "after removeIf");
        check(s.addAll(Arrays.asList("d", "e", "f")), "addAll");
        check(s.containsAll(Arrays.asList("b", "e")), "containsAll");
        check(s.removeAll(Arrays.asList("b", "missing")), "removeAll");
        check(s.retainAll(Arrays.asList("d", "f", "other")), "retainAll");
        check(Arrays.asList("d", "f").equals(new ArrayList<>(s)), "after retainAll");
        String[] arr = s.toArray(new String[0]);
        check(arr.length == 2 && "d".equals(arr[0]) && "f".equals(arr[1]), "toArray(T[])");
        String[] arrFn = s.toArray(String[]::new);
        check(arrFn.length == 2 && "d".equals(arrFn[0]) && "f".equals(arrFn[1]), "toArray(IntFunction)");

        List<String> viaForEach = new ArrayList<>();
        s.forEach(viaForEach::add);
        check(Arrays.asList("d", "f").equals(viaForEach), "forEach");
        check(s.stream().count() == 2, "stream");

        s.clear();
        check(s.isEmpty() && s.size() == 0, "clear");

        // Concurrent add/iterate/remove stress
        CopyOnWriteArraySet<Integer> conc = new CopyOnWriteArraySet<>();
        Thread[] threads = new Thread[4];
        for (int t = 0; t < threads.length; t++) {
            final int tid = t;
            threads[t] = new Thread(() -> {
                for (int i = 0; i < 100; i++) {
                    conc.add(tid * 100 + i);
                    int sum = 0;
                    for (Integer v : conc) sum += v;
                    if (sum < 0) throw new AssertionError("unreachable");
                }
            });
            threads[t].start();
        }
        for (Thread t : threads) t.join();
        check(conc.size() == 400, "concurrent size=" + conc.size());

        System.out.println("COW_SET_OK");
    }
}
