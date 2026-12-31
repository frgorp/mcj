import java.util.*;
import java.util.concurrent.*;

public class CollectionSuperclassTest {
    enum Color { RED, GREEN, BLUE }

    static void check(boolean cond, String msg) {
        if (!cond) {
            throw new AssertionError("FAIL: " + msg);
        }
    }

    static void checkAbstractCollection(Object obj, String name, int expectedSize) {
        check(obj instanceof AbstractCollection, name + " instanceof AbstractCollection");
        AbstractCollection<?> ac = (AbstractCollection<?>) obj;
        check(ac.size() == expectedSize, name + ".size()");
        check(ac.isEmpty() == (expectedSize == 0), name + ".isEmpty()");
        check(ac.iterator() != null, name + ".iterator()");
        check(ac.toArray().length == expectedSize, name + ".toArray()");
    }

    static void checkAbstractList(Object obj, String name, int expectedSize, Object first) {
        checkAbstractCollection(obj, name, expectedSize);
        check(obj instanceof AbstractList, name + " instanceof AbstractList");
        AbstractList<?> al = (AbstractList<?>) obj;
        check(al.size() == expectedSize, name + " as AbstractList.size()");
        check(Objects.equals(al.get(0), first), name + " as AbstractList.get(0)");
    }

    static void checkAbstractSet(Object obj, String name, int expectedSize) {
        checkAbstractCollection(obj, name, expectedSize);
        check(obj instanceof AbstractSet, name + " instanceof AbstractSet");
        AbstractSet<?> as = (AbstractSet<?>) obj;
        check(as.size() == expectedSize, name + " as AbstractSet.size()");
        check(as.iterator() != null, name + " as AbstractSet.iterator()");
    }

    static void checkAbstractQueue(Object obj, String name, int expectedSize) {
        checkAbstractCollection(obj, name, expectedSize);
        check(obj instanceof AbstractQueue, name + " instanceof AbstractQueue");
        AbstractQueue<?> aq = (AbstractQueue<?>) obj;
        check(aq.size() == expectedSize, name + " as AbstractQueue.size()");
        check(aq.isEmpty() == (expectedSize == 0), name + " as AbstractQueue.isEmpty()");
        check(aq.iterator() != null, name + " as AbstractQueue.iterator()");
    }

    static void checkAbstractMap(Object obj, String name, int expectedSize, Object key, Object val) {
        check(obj instanceof AbstractMap, name + " instanceof AbstractMap");
        AbstractMap<?, ?> am = (AbstractMap<?, ?>) obj;
        check(am.size() == expectedSize, name + ".size()");
        check(am.isEmpty() == (expectedSize == 0), name + ".isEmpty()");
        check(Objects.equals(am.get(key), val), name + ".get(key)");
        check(!(obj instanceof AbstractCollection), name + " !instanceof AbstractCollection");
    }

    public static void main(String[] args) {
        ArrayList<String> arrayList = new ArrayList<>();
        arrayList.add("a");
        checkAbstractList(arrayList, "ArrayList", 1, "a");

        Vector<String> vector = new Vector<>();
        vector.add("v");
        checkAbstractList(vector, "Vector", 1, "v");

        Stack<String> stack = new Stack<>();
        stack.push("s");
        checkAbstractList(stack, "Stack", 1, "s");
        check(stack instanceof Vector, "Stack instanceof Vector");
        Vector<?> stackAsVec = (Vector<?>) stack;
        check(Objects.equals(stackAsVec.get(0), "s"), "Stack as Vector.get(0)");

        LinkedList<String> linkedList = new LinkedList<>();
        linkedList.add("l");
        checkAbstractList(linkedList, "LinkedList", 1, "l");
        check(linkedList instanceof AbstractSequentialList, "LinkedList instanceof AbstractSequentialList");
        AbstractSequentialList<?> asl = (AbstractSequentialList<?>) linkedList;
        check(Objects.equals(asl.get(0), "l"), "LinkedList as AbstractSequentialList.get(0)");

        ArrayDeque<String> arrayDeque = new ArrayDeque<>();
        arrayDeque.add("d");
        checkAbstractCollection(arrayDeque, "ArrayDeque", 1);
        check(!(((Object) arrayDeque) instanceof AbstractList), "ArrayDeque !instanceof AbstractList");
        check(!(((Object) arrayDeque) instanceof AbstractQueue), "ArrayDeque !instanceof AbstractQueue");

        CopyOnWriteArrayList<String> cowal = new CopyOnWriteArrayList<>();
        cowal.add("c");
        check(!(((Object) cowal) instanceof AbstractList), "CopyOnWriteArrayList !instanceof AbstractList");
        check(!(((Object) cowal) instanceof AbstractCollection), "CopyOnWriteArrayList !instanceof AbstractCollection");

        PriorityQueue<Integer> pq = new PriorityQueue<>();
        pq.add(3);
        checkAbstractQueue(pq, "PriorityQueue", 1);

        ArrayBlockingQueue<Integer> abq = new ArrayBlockingQueue<>(4);
        abq.add(1);
        checkAbstractQueue(abq, "ArrayBlockingQueue", 1);

        LinkedBlockingQueue<Integer> lbq = new LinkedBlockingQueue<>();
        lbq.add(1);
        checkAbstractQueue(lbq, "LinkedBlockingQueue", 1);

        LinkedBlockingDeque<Integer> lbd = new LinkedBlockingDeque<>();
        lbd.add(1);
        checkAbstractQueue(lbd, "LinkedBlockingDeque", 1);

        LinkedTransferQueue<Integer> ltq = new LinkedTransferQueue<>();
        ltq.add(1);
        checkAbstractQueue(ltq, "LinkedTransferQueue", 1);

        SynchronousQueue<Integer> sq = new SynchronousQueue<>();
        checkAbstractQueue(sq, "SynchronousQueue", 0);

        ConcurrentLinkedQueue<Integer> clq = new ConcurrentLinkedQueue<>();
        clq.add(1);
        checkAbstractQueue(clq, "ConcurrentLinkedQueue", 1);

        PriorityBlockingQueue<Integer> pbq = new PriorityBlockingQueue<>();
        pbq.add(2);
        checkAbstractQueue(pbq, "PriorityBlockingQueue", 1);
        check(pbq instanceof Queue, "PriorityBlockingQueue instanceof Queue");
        check(!(((Object) pbq) instanceof PriorityQueue), "PriorityBlockingQueue !instanceof PriorityQueue");

        ConcurrentLinkedDeque<Integer> cld = new ConcurrentLinkedDeque<>();
        cld.add(4);
        checkAbstractCollection(cld, "ConcurrentLinkedDeque", 1);
        check(cld instanceof Deque, "ConcurrentLinkedDeque instanceof Deque");
        check(cld instanceof java.io.Serializable, "ConcurrentLinkedDeque instanceof Serializable");
        check(!(cld instanceof Cloneable), "ConcurrentLinkedDeque !instanceof Cloneable");
        check(!(((Object) cld) instanceof ArrayDeque), "ConcurrentLinkedDeque !instanceof ArrayDeque");
        check(!(((Object) cld) instanceof AbstractQueue), "ConcurrentLinkedDeque !instanceof AbstractQueue");

        HashSet<String> hashSet = new HashSet<>();
        hashSet.add("h");
        checkAbstractSet(hashSet, "HashSet", 1);

        LinkedHashSet<String> linkedHashSet = new LinkedHashSet<>();
        linkedHashSet.add("lh");
        checkAbstractSet(linkedHashSet, "LinkedHashSet", 1);
        check(linkedHashSet instanceof HashSet, "LinkedHashSet instanceof HashSet");

        TreeSet<String> treeSet = new TreeSet<>();
        treeSet.add("t");
        checkAbstractSet(treeSet, "TreeSet", 1);

        EnumSet<Color> enumSet = EnumSet.of(Color.RED);
        checkAbstractSet(enumSet, "EnumSet", 1);
        check(enumSet instanceof Set, "EnumSet instanceof Set");
        check(enumSet instanceof Cloneable, "EnumSet instanceof Cloneable");
        check(enumSet instanceof java.io.Serializable, "EnumSet instanceof Serializable");
        check(!(((Object) enumSet) instanceof HashSet), "EnumSet !instanceof HashSet");

        ConcurrentSkipListSet<String> csls = new ConcurrentSkipListSet<>();
        csls.add("cs");
        checkAbstractSet(csls, "ConcurrentSkipListSet", 1);
        check(csls instanceof NavigableSet, "ConcurrentSkipListSet instanceof NavigableSet");
        check(csls instanceof Cloneable, "ConcurrentSkipListSet instanceof Cloneable");
        check(csls instanceof java.io.Serializable, "ConcurrentSkipListSet instanceof Serializable");
        check(!(((Object) csls) instanceof TreeSet), "ConcurrentSkipListSet !instanceof TreeSet");

        HashMap<String, Integer> hashMap = new HashMap<>();
        hashMap.put("k", 1);
        checkAbstractMap(hashMap, "HashMap", 1, "k", 1);

        LinkedHashMap<String, Integer> linkedHashMap = new LinkedHashMap<>();
        linkedHashMap.put("k", 2);
        checkAbstractMap(linkedHashMap, "LinkedHashMap", 1, "k", 2);
        check(linkedHashMap instanceof HashMap, "LinkedHashMap instanceof HashMap");

        TreeMap<String, Integer> treeMap = new TreeMap<>();
        treeMap.put("k", 3);
        checkAbstractMap(treeMap, "TreeMap", 1, "k", 3);

        IdentityHashMap<String, Integer> ihm = new IdentityHashMap<>();
        ihm.put("k", 4);
        checkAbstractMap(ihm, "IdentityHashMap", 1, "k", 4);

        WeakHashMap<String, Integer> whm = new WeakHashMap<>();
        whm.put("k", 5);
        checkAbstractMap(whm, "WeakHashMap", 1, "k", 5);

        EnumMap<Color, Integer> enumMap = new EnumMap<>(Color.class);
        enumMap.put(Color.RED, 6);
        checkAbstractMap(enumMap, "EnumMap", 1, Color.RED, 6);

        ConcurrentHashMap<String, Integer> chm = new ConcurrentHashMap<>();
        chm.put("k", 7);
        checkAbstractMap(chm, "ConcurrentHashMap", 1, "k", 7);

        ConcurrentSkipListMap<String, Integer> cslm = new ConcurrentSkipListMap<>();
        cslm.put("k", 8);
        checkAbstractMap(cslm, "ConcurrentSkipListMap", 1, "k", 8);
        check(cslm instanceof NavigableMap, "ConcurrentSkipListMap instanceof NavigableMap");
        check(cslm instanceof ConcurrentMap, "ConcurrentSkipListMap instanceof ConcurrentMap");
        check(cslm instanceof Cloneable, "ConcurrentSkipListMap instanceof Cloneable");
        check(cslm instanceof java.io.Serializable, "ConcurrentSkipListMap instanceof Serializable");
        check(!(((Object) cslm) instanceof TreeMap), "ConcurrentSkipListMap !instanceof TreeMap");

        System.out.println("COLLECTION_SUPERCLASS_OK");
    }
}
