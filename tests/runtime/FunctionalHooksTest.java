import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.concurrent.Callable;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.function.BiConsumer;
import java.util.function.BiFunction;
import java.util.function.BinaryOperator;
import java.util.function.Consumer;
import java.util.function.Function;
import java.util.function.IntPredicate;
import java.util.function.Predicate;
import java.util.function.Supplier;
import java.util.function.UnaryOperator;
import java.util.stream.Collectors;
import java.util.stream.IntStream;

// Regression test for FR-34: McjObjHooks wiring and fallback for Predicate.test and sibling
// functional-interface hooks across direct impls, sub-interfaces (including Guava-style
// default bridge methods like Predicate.test -> apply, Callable.call -> runVoid, and
// multi-level interface inheritance), concrete/abstract subclasses, generic bridges,
// enums, and invokedynamic lambdas/method-references.
public final class FunctionalHooksTest {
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

    // Guava-style Predicate sub-interface: SAM is apply(T), test(T) is a default bridge.
    interface GuavaPred<T> extends Predicate<T> {
        boolean apply(T input);

        @Override
        default boolean test(T input) {
            return apply(input);
        }
    }

    // Multi-level sub-interface inheriting default test(T) transitively.
    interface SubGuavaPred<T> extends GuavaPred<T> {
    }

    // Sub-interface overriding default test(T) (more specific must win).
    interface InvertedGuavaPred<T> extends GuavaPred<T> {
        @Override
        default boolean test(T input) {
            return !apply(input);
        }
    }

    // Specialized sub-interface requiring a bridge method (test(String) -> test(Object)).
    interface StrPred extends Predicate<String> {
        @Override
        boolean test(String s);
    }

    // Sub-interfaces with default methods for sibling functional interfaces.
    interface CustomFn<T, R> extends Function<T, R> {
        R convert(T input);

        @Override
        default R apply(T input) {
            return convert(input);
        }
    }

    interface CustomUnary extends UnaryOperator<String> {
        String transform(String s);

        @Override
        default String apply(String s) {
            return transform(s);
        }
    }

    interface CustomBiFn<A, B, R> extends BiFunction<A, B, R> {
        R combine(A a, B b);

        @Override
        default R apply(A a, B b) {
            return combine(a, b);
        }
    }

    interface CustomBinOp extends BinaryOperator<Integer> {
        Integer merge(Integer a, Integer b);

        @Override
        default Integer apply(Integer a, Integer b) {
            return merge(a, b);
        }
    }

    interface CustomConsumer<T> extends Consumer<T> {
        void consume(T x);

        @Override
        default void accept(T x) {
            consume(x);
        }
    }

    interface CustomBiConsumer<K, V> extends BiConsumer<K, V> {
        void visit(K k, V v);

        @Override
        default void accept(K k, V v) {
            visit(k, v);
        }
    }

    interface CustomSupplier<T> extends Supplier<T> {
        T produce();

        @Override
        default T get() {
            return produce();
        }
    }

    // R8 z4-style Callable<Void> sub-interface with default call().
    interface VoidAction extends Callable<Void> {
        void runVoid();

        @Override
        default Void call() {
            runVoid();
            return null;
        }
    }

    // Primitive functional sub-interface with default test(int).
    interface CustomIntPred extends IntPredicate {
        boolean matches(int x);

        @Override
        default boolean test(int x) {
            return matches(x);
        }
    }

    // Concrete / abstract class hierarchies and enum implementing GuavaPred.
    static final class DirectPred implements Predicate<String> {
        @Override
        public boolean test(String s) {
            return s.length() > 2;
        }
    }

    static abstract class BasePred implements Predicate<String> {
        private final String prefix;

        BasePred(String prefix) {
            this.prefix = prefix;
        }

        @Override
        public boolean test(String s) {
            return s.startsWith(prefix);
        }
    }

    static final class ChildPred extends BasePred {
        ChildPred(String prefix) {
            super(prefix);
        }
    }

    static final class GuavaPredClass implements GuavaPred<String> {
        @Override
        public boolean apply(String input) {
            return input.contains("a");
        }
    }

    enum ConstPred implements GuavaPred<Object> {
        ALWAYS_TRUE {
            @Override
            public boolean apply(Object o) {
                return true;
            }
        },
        ALWAYS_FALSE {
            @Override
            public boolean apply(Object o) {
                return false;
            }
        }
    }

    private static boolean startsWithA(String s) {
        return s.startsWith("a");
    }

    private static void testPredicates() {
        List<String> src = Arrays.asList("a", "ab", "abc", "bc", "def");

        // Direct class, inherited abstract base, class with default test, enum constants
        checkEq(src.stream().filter(new DirectPred()).collect(Collectors.toList()),
            "[abc, def]", "DirectPred");
        checkEq(src.stream().filter(new ChildPred("a")).collect(Collectors.toList()),
            "[a, ab, abc]", "ChildPred");
        checkEq(src.stream().filter(new GuavaPredClass()).collect(Collectors.toList()),
            "[a, ab, abc]", "GuavaPredClass");
        checkEq(src.stream().filter(ConstPred.ALWAYS_TRUE).count(), 5L, "ConstPred.ALWAYS_TRUE");
        checkEq(src.stream().filter(ConstPred.ALWAYS_FALSE).count(), 0L, "ConstPred.ALWAYS_FALSE");

        // IndyLambda targeting Guava-style sub-interface (default test -> apply)
        GuavaPred<String> gpLam = s -> s.endsWith("c");
        checkEq(src.stream().filter(gpLam).collect(Collectors.toList()),
            "[abc, bc]", "GuavaPred lambda via Stream.filter");

        // Method reference targeting Guava-style sub-interface
        GuavaPred<String> gpRef = FunctionalHooksTest::startsWithA;
        List<String> mut = new ArrayList<>(src);
        mut.removeIf(gpRef);
        checkEq(mut, "[bc, def]", "GuavaPred method-ref via Collection.removeIf");

        // Multi-level sub-interface lambda
        SubGuavaPred<String> subLam = s -> s.length() == 2;
        checkEq(src.stream().filter(subLam).collect(Collectors.toList()),
            "[ab, bc]", "SubGuavaPred lambda");

        // Overridden default test (more specific sub-interface wins)
        InvertedGuavaPred<String> invLam = s -> s.length() <= 2;
        checkEq(src.stream().filter(invLam).collect(Collectors.toList()),
            "[abc, def]", "InvertedGuavaPred lambda");

        // Specialized sub-interface bridge lambda
        StrPred spLam = s -> s.equals("def");
        checkEq(src.stream().filter(spLam).collect(Collectors.toList()),
            "[def]", "StrPred bridge lambda");

        // Direct Predicate.test on GuavaPred lambda + combinators (and/or/negate/not)
        Predicate<String> asPred = gpLam;
        check(asPred.test("abc"), "Predicate.test(abc)");
        check(!asPred.test("ab"), "Predicate.test(ab)");
        checkEq(src.stream().filter(gpLam.and(gpRef)).collect(Collectors.toList()),
            "[abc]", "Predicate.and");
        checkEq(src.stream().filter(spLam.or(gpRef)).collect(Collectors.toList()),
            "[a, ab, abc, def]", "Predicate.or");
        checkEq(src.stream().filter(gpLam.negate()).collect(Collectors.toList()),
            "[a, ab, def]", "Predicate.negate");
        checkEq(src.stream().filter(Predicate.not(gpRef)).collect(Collectors.toList()),
            "[bc, def]", "Predicate.not");

        // Primitive IntPredicate sub-interface with default test(int)
        CustomIntPred even = x -> (x & 1) == 0;
        check(IntStream.of(1, 2, 3, 4).filter(even).anyMatch(x -> x == 4), "CustomIntPred");
    }

    private static void testSiblingFunctionalInterfaces() throws Exception {
        // Function & UnaryOperator
        CustomFn<String, Integer> lenFn = String::length;
        Map<String, Integer> map = new HashMap<>();
        map.computeIfAbsent("hello", lenFn);
        checkEq(map.get("hello"), 5, "CustomFn via Map.computeIfAbsent");

        CustomUnary upper = String::toUpperCase;
        List<String> words = new ArrayList<>(Arrays.asList("a", "b"));
        words.replaceAll(upper);
        checkEq(words, "[A, B]", "CustomUnary via List.replaceAll");

        // BiFunction & BinaryOperator
        CustomBiFn<String, Integer, Integer> addLen = (k, v) -> k.length() + (v == null ? 0 : v);
        map.compute("hello", addLen);
        checkEq(map.get("hello"), 10, "CustomBiFn via Map.compute");

        CustomBinOp sum = (a, b) -> a + b;
        map.merge("hello", 7, sum);
        checkEq(map.get("hello"), 17, "CustomBinOp via Map.merge");

        // Consumer & BiConsumer
        List<String> seen = new ArrayList<>();
        CustomConsumer<String> collector = seen::add;
        words.forEach(collector);
        checkEq(seen, "[A, B]", "CustomConsumer via List.forEach");

        List<String> entries = new ArrayList<>();
        CustomBiConsumer<String, Integer> bi = (k, v) -> entries.add(k + "=" + v);
        map.forEach(bi);
        checkEq(entries, "[hello=17]", "CustomBiConsumer via Map.forEach");

        // Supplier
        CustomSupplier<String> sup = () -> "fallback";
        checkEq(Objects.requireNonNullElseGet(null, sup), "fallback",
            "CustomSupplier via Objects.requireNonNullElseGet");

        // Callable sub-interface with default call() (R8 z4 pattern)
        final int[] ran = {0};
        VoidAction act = () -> ran[0]++;
        ExecutorService es = Executors.newSingleThreadExecutor();
        try {
            es.submit(act).get();
        } finally {
            es.shutdown();
        }
        checkEq(ran[0], 1, "VoidAction (Callable default call)");
    }

    public static void main(String[] argv) throws Exception {
        testPredicates();
        testSiblingFunctionalInterfaces();
        System.out.println("FUNCTIONAL_HOOKS_OK");
    }
}
