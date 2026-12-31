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

        System.out.println("TURBINE_JDK21_OK");
    }
}
