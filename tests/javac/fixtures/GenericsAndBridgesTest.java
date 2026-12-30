import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

public class GenericsAndBridgesTest {
    static class NumBox<T extends Number> {
        final T val;
        NumBox(T val) { this.val = val; }
        int asInt() { return val.intValue(); }
        T get() { return val; }
    }

    static <T extends Comparable<T>> T maxOf(T a, T b) {
        return a.compareTo(b) >= 0 ? a : b;
    }

    static class Item implements Comparable<Item> {
        final int v;
        Item(int v) { this.v = v; }
        @Override
        public int compareTo(Item o) { return Integer.compare(this.v, o.v); }
        @Override
        public String toString() { return "I" + v; }
    }

    static class Base {
        Object produce() { return "base"; }
    }
    static class Sub extends Base {
        @Override
        String produce() { return "sub"; }
    }

    static double sumWild(List<? extends Number> xs) {
        double s = 0;
        for (Number n : xs) s += n.doubleValue();
        return s;
    }

    static void addSuper(List<? super Integer> dst, int v) {
        dst.add(v);
    }

    static String joinVarargs(String sep, Object... parts) {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < parts.length; i++) {
            if (i > 0) sb.append(sep);
            sb.append(parts[i]);
        }
        return sb.toString();
    }

    static String pick(byte b) { return "byte"; }
    static String pick(int i) { return "int"; }
    static String pick(long l) { return "long"; }

    public static void main(String[] args) {
        NumBox<Double> nb = new NumBox<>(42.9);
        System.out.println("nb=" + nb.asInt() + "," + nb.get().intValue());

        List<Item> items = new ArrayList<>();
        items.add(new Item(3));
        items.add(new Item(1));
        items.add(new Item(2));
        Collections.sort(items);
        System.out.println("sorted=" + items);
        System.out.println("max=" + maxOf(new Item(5), new Item(9)));

        // Anonymous Comparator bridge method
        List<String> words = new ArrayList<>();
        words.add("banana");
        words.add("a");
        words.add("cat");
        Collections.sort(words, new Comparator<String>() {
            @Override
            public int compare(String a, String b) { return Integer.compare(a.length(), b.length()); }
        });
        System.out.println("words=" + words);

        // Generic propagation
        System.out.println("firstLen=" + words.get(0).length());
        StringBuilder collected = new StringBuilder();
        words.forEach(w -> collected.append(w.length()));
        System.out.println("lens=" + collected);

        Map<String, Integer> map = new HashMap<>();
        map.put("x", 10);
        System.out.println("map=" + (map.get("x") + 5));

        // Covariant return bridge
        Base b = new Sub();
        System.out.println("cov=" + b.produce());

        // Wildcards & array covariance & clone
        List<Integer> ints = new ArrayList<>();
        addSuper(ints, 4);
        addSuper(ints, 6);
        System.out.println("sumWild=" + sumWild(ints));

        int[] a1 = {1, 2, 3};
        int[] a2 = a1.clone();
        a2[0] = 99;
        System.out.println("clone=" + a1[0] + "," + a2[0]);

        String[] sa = {"hi"};
        Object[] oa = sa;
        System.out.println("covArr=" + oa[0]);

        // Boxed compound assignment & inc/dec
        Integer bi = 10;
        bi += 5;
        bi++;
        ++bi;
        Long bl = 100L;
        bl += 23;
        System.out.println("boxed=" + bi + "," + bl);

        // Ternary with null / boxing / char-int
        boolean t = true;
        boolean f = false;
        Integer tn = f ? 1 : null;
        int tb = t ? Integer.valueOf(7) : 2;
        char tc = t ? 'A' : 66;
        System.out.println("tern=" + tn + "," + tb + "," + tc);

        // Varargs & overload specificity
        short sh = 5;
        System.out.println(joinVarargs("-", "a", 1, true) + "|" + pick((byte) 1) + "|" + pick(sh) + "|" + pick(1L));
    }
}
