import java.util.ArrayList;

public class VarAndPatternsTest {
    static String describe(Object o) {
        if (o instanceof String s && s.length() > 3) {
            return "long:" + s.toUpperCase();
        }
        if (o instanceof final String s) {
            return "short:" + s.length();
        }
        // Reuse same name `s` with a DIFFERENT type (Integer)!
        if (o instanceof Integer s) {
            return "int:" + (s + 1);
        }
        return "other:" + o;
    }

    static String guardReturn(Object o) {
        if (!(o instanceof String s)) {
            return "not-string";
        }
        return "len=" + s.length() + ",val=" + s;
    }

    static String guardOr(Object o) {
        if (!(o instanceof String s) || s.isEmpty()) {
            return "empty-or-not-str";
        }
        return "nonempty:" + s.charAt(0);
    }

    static int ternaryPattern(Object o) {
        return o instanceof String s ? s.length() : -1;
    }

    static class Box implements AutoCloseable {
        final int v;
        Box(int v) { this.v = v; }
        public void close() { System.out.println("closed:" + v); }
    }

    public static void main(String[] args) {
        var x = 10;
        var y = 3.5;
        var arr = new int[]{2, 4, 6};
        var sum = 0;
        for (var i = 0; i < arr.length; i++) sum += arr[i];
        System.out.println(x + ":" + y + ":" + sum);

        var list = new ArrayList<String>();
        list.add("hi");
        list.add("world");
        var totalLen = 0;
        for (var s : list) totalLen += s.length();
        System.out.println("totalLen=" + totalLen);

        try (var b = new Box(42)) {
            System.out.println("box=" + b.v);
        }

        Object[] vals = {"hello", "hi", 7, null, true};
        for (var v : vals) {
            System.out.println(describe(v) + "|" + guardReturn(v) + "|" + guardOr(v) + "|" + ternaryPattern(v));
        }
        System.out.println(guardOr(""));
        System.out.println(guardOr("abc"));
    }
}
