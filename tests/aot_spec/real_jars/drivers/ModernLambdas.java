import java.util.function.*;

public class ModernLambdas {
    @FunctionalInterface
    interface IntPairOp {
        int apply(int a, int b);
        default int applyTwice(int a, int b) { return apply(apply(a, b), b); }
    }

    static class Greeter {
        final String prefix;
        Greeter(String prefix) { this.prefix = prefix; }
        String greet(String name) { return prefix + ":" + name; }
        static String shout(String s) { return s.toUpperCase() + "!"; }
    }

    final int bias = 100;

    int runInstanceCapture(int delta) {
        IntUnaryOperator op = x -> x + this.bias + delta;
        return op.applyAsInt(7);
    }

    public static void main(String[] args) {
        // Stateless lambda + default method
        IntPairOp add = (a, b) -> a + b;
        System.out.println("add=" + add.apply(3, 4) + ",twice=" + add.applyTwice(3, 4));

        // Capturing primitives and reference
        int factor = 3;
        long offset = 10L;
        String tag = "val";
        Function<Integer, String> fmt = n -> tag + "=" + (n * factor + offset);
        System.out.println(fmt.apply(5));

        // Capturing this + local
        System.out.println("inst=" + new ModernLambdas().runInstanceCapture(5));

        // Static method ref
        UnaryOperator<String> shouter = Greeter::shout;
        System.out.println(shouter.apply("mcj"));

        // Bound instance method ref
        Greeter g = new Greeter("hello");
        UnaryOperator<String> bound = g::greet;
        System.out.println(bound.apply("aot"));

        // Unbound instance method ref
        Function<String, Integer> lenFn = String::length;
        System.out.println("len=" + lenFn.apply("conformance"));

        // Constructor ref & array constructor ref
        Function<String, Greeter> ctor = Greeter::new;
        System.out.println(ctor.apply("ctor").greet("ok"));
        IntFunction<String[]> arrCtor = String[]::new;
        String[] arr = arrCtor.apply(3);
        System.out.println("arrLen=" + arr.length);
    }
}
