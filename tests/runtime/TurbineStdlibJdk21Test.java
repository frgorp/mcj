import java.time.Duration;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.NoSuchElementException;
import java.util.SequencedSet;

public class TurbineStdlibJdk21Test {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    public static void main(String[] args) {
        LinkedHashMap<String, Integer> map = new LinkedHashMap<>();
        map.put("a", 1);
        map.put("b", 2);
        map.put("c", 3);

        SequencedSet<String> ks = map.sequencedKeySet();
        check(ks.size() == 3 && !ks.isEmpty(), "ks size");
        check("a".equals(ks.getFirst()) && "c".equals(ks.getLast()), "ks first/last");

        List<String> fwd = new ArrayList<>();
        for (String s : ks) fwd.add(s);
        check(List.of("a", "b", "c").equals(fwd), "ks fwd: " + fwd);

        SequencedSet<String> rev = ks.reversed();
        check("c".equals(rev.getFirst()) && "a".equals(rev.getLast()), "rev first/last");
        List<String> back = new ArrayList<>();
        for (String s : rev) back.add(s);
        check(List.of("c", "b", "a").equals(back), "ks rev: " + back);

        check("c".equals(ks.removeLast()) && map.size() == 2 && !map.containsKey("c"), "ks removeLast");
        check("a".equals(ks.removeFirst()) && map.size() == 1 && "b".equals(ks.getFirst()), "ks removeFirst");
        check(ks.remove("b") && map.isEmpty(), "ks remove");

        boolean threw = false;
        try { ks.getLast(); } catch (NoSuchElementException e) { threw = true; }
        check(threw, "ks getLast empty");
        threw = false;
        try { ks.addFirst("x"); } catch (UnsupportedOperationException e) { threw = true; }
        check(threw, "ks addFirst uoe");

        StringBuilder sb = new StringBuilder();
        sb.repeat("ab", 3).repeat((CharSequence) null, 1).repeat('!', 2).repeat(0x1F600, 1);
        check("abababnull!!\uD83D\uDE00".equals(sb.toString()), "sb repeat: " + sb);
        threw = false;
        try { sb.repeat("x", -1); } catch (IllegalArgumentException e) { threw = true; }
        check(threw, "sb repeat neg");

        check(Duration.ofNanos(1).isPositive() && !Duration.ZERO.isPositive() && !Duration.ofNanos(-1).isPositive(), "dur isPositive");

        MatchException me = new MatchException("m", null);
        check("m".equals(me.getMessage()), "MatchException");

        // List extends SequencedCollection (getFirst/getLast/addFirst/addLast/removeFirst/removeLast).
        List<String> al = new ArrayList<>();
        check(al instanceof java.util.SequencedCollection, "ArrayList instanceof SequencedCollection");
        al.addLast("mid");
        al.addFirst("head");
        al.addLast("tail");
        check("head".equals(al.getFirst()) && "tail".equals(al.getLast()), "al first/last");
        check("head".equals(al.removeFirst()) && "tail".equals(al.removeLast()), "al removeFirst/Last");
        check(List.of("mid").equals(al), "al remaining");
        al.removeFirst();
        threw = false;
        try { al.getFirst(); } catch (NoSuchElementException e) { threw = true; }
        check(threw, "al empty getFirst");

        // Custom AbstractList subclass (mirrors Guava ImmutableList.getLast() in turbine).
        List<String> ro = new java.util.AbstractList<String>() {
            private final String[] data = {"x", "y", "z"};
            @Override public String get(int i) { return data[i]; }
            @Override public int size() { return data.length; }
        };
        check("x".equals(ro.getFirst()) && "z".equals(ro.getLast()), "custom List first/last");
        threw = false;
        try { ro.addFirst("w"); } catch (UnsupportedOperationException e) { threw = true; }
        check(threw, "ro addFirst uoe");
        threw = false;
        try { ro.removeLast(); } catch (UnsupportedOperationException e) { threw = true; }
        check(threw, "ro removeLast uoe");

        // Mutable custom AbstractList subclass.
        List<String> mut = new java.util.AbstractList<String>() {
            private final ArrayList<String> inner = new ArrayList<>();
            @Override public String get(int i) { return inner.get(i); }
            @Override public int size() { return inner.size(); }
            @Override public void add(int i, String s) { inner.add(i, s); }
            @Override public String remove(int i) { return inner.remove(i); }
        };
        mut.addLast("b");
        mut.addFirst("a");
        mut.addLast("c");
        check("a".equals(mut.getFirst()) && "c".equals(mut.getLast()), "mut first/last");
        check("a".equals(mut.removeFirst()) && "c".equals(mut.removeLast()), "mut removeFirst/Last");
        check("b".equals(mut.removeLast()), "mut removeLast final");
        threw = false;
        try { mut.getLast(); } catch (NoSuchElementException e) { threw = true; }
        check(threw, "mut empty getLast");
        threw = false;
        try { mut.removeFirst(); } catch (NoSuchElementException e) { threw = true; }
        check(threw, "mut empty removeFirst");

        // Empty unmodifiable List.of() throws UOE on removeFirst/removeLast.
        check("x".equals(List.of("x", "y").getFirst()) && "y".equals(List.of("x", "y").getLast()), "List.of first/last");
        threw = false;
        try { List.<String>of().removeFirst(); } catch (UnsupportedOperationException e) { threw = true; }
        check(threw, "empty List.of removeFirst uoe");
        threw = false;
        try { List.<String>of().removeLast(); } catch (UnsupportedOperationException e) { threw = true; }
        check(threw, "empty List.of removeLast uoe");

        System.out.println("TURBINE_JDK21_OK");
    }
}
