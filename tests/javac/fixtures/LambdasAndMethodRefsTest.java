import java.io.Serializable;
import java.util.ArrayList;
import java.util.function.BiFunction;
import java.util.function.Consumer;
import java.util.function.Function;
import java.util.function.IntBinaryOperator;
import java.util.function.IntFunction;
import java.util.function.Supplier;

public class LambdasAndMethodRefsTest {
    int evalCount = 0;
    String tag = "OUTER";

    static class Counter {
        final int id;
        int n = 0;
        Counter(int id) { this.id = id; }
        int inc(int d) { n += d; return id * 100 + n; }
    }

    Counter makeCounter() {
        evalCount++;
        return new Counter(evalCount);
    }

    String helper(String s) { return tag + ":" + s; }

    void runInstance() {
        // Bound receiver evaluated ONCE at method-ref creation time!
        Function<Integer, Integer> fn = makeCounter()::inc;
        System.out.println("bound=" + fn.apply(5) + "," + fn.apply(3) + ",evals=" + evalCount);

        // this::helper
        Function<String, String> th = this::helper;
        System.out.println("thisRef=" + th.apply("ok"));

        // Nested lambda capturing outer `this` and multi-level locals
        String L1 = "a";
        Supplier<Supplier<String>> nested = () -> {
            String L2 = "b";
            return () -> this.tag + ":" + L1 + ":" + L2;
        };
        System.out.println("nested=" + nested.get().get());
    }

    public static void main(String[] args) {
        // Static method ref
        Function<String, Integer> parse = Integer::parseInt;
        IntBinaryOperator max = Math::max;
        System.out.println("static=" + parse.apply("123") + "," + max.applyAsInt(4, 9));

        // Bound local & static field method ref
        String prefix = "hi-";
        Function<String, String> concat = prefix::concat;
        Consumer<String> printer = System.out::println;
        printer.accept("concat=" + concat.apply("there"));

        // Unbound instance method ref
        Function<String, Integer> len = String::length;
        BiFunction<String, String, Integer> cmp = String::compareTo;
        System.out.println("unbound=" + len.apply("hello") + "," + (cmp.apply("a", "b") < 0));

        // Constructor refs (simple, qualified, generic)
        Supplier<StringBuilder> sbCtor = StringBuilder::new;
        Function<String, String> sCtor = String::new;
        Supplier<ArrayList<String>> alCtor = java.util.ArrayList::new;
        Supplier<ArrayList<String>> algCtor = ArrayList<String>::new;
        System.out.println("ctors=" + sbCtor.get().append("z") + "," + sCtor.apply("ok") + "," + alCtor.get().size() + "," + algCtor.get().size());

        // Array constructor & method refs
        IntFunction<int[]> intArr = int[]::new;
        IntFunction<String[]> strArr = String[]::new;
        Function<String[], String[]> arrClone = String[]::clone;
        int[] ia = intArr.apply(4);
        String[] sa = strArr.apply(2);
        sa[0] = "k";
        String[] sc = arrClone.apply(sa);
        sc[0] = "m";
        System.out.println("arrRef=" + ia.length + "," + sa.length + "," + sa[0] + "," + sc[0]);

        // Explicit-typed lambda on generic SAM
        Consumer<String> typed = (String s) -> System.out.println("typed=" + s.length());
        typed.accept("abcd");

        // Cast to lambda & intersection cast
        Object r1 = (Runnable) () -> System.out.println("cast-run");
        ((Runnable) r1).run();
        Runnable r2 = (Runnable & Serializable) () -> System.out.println("inter-run");
        r2.run();

        new LambdasAndMethodRefsTest().runInstance();
    }
}
