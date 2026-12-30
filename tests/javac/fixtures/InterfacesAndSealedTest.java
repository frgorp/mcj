import java.util.Comparator;
import java.util.List;
import java.util.Map;
import java.util.stream.IntStream;

public class InterfacesAndSealedTest {
    interface A {
        int BASE = 100;
        default String greet(String name) {
            return wrap("A:" + name);
        }
        static int add(int x, int y) {
            return privStatic(x) + privStatic(y);
        }
        private String wrap(String s) {
            return "[" + s + ":" + BASE + "]";
        }
        private static int privStatic(int v) {
            return v * 2;
        }
    }

    interface B {
        default String greet(String name) {
            return "B:" + name;
        }
        default int choose(boolean flag) {
            if (flag) return 10;
            else return 20;
        }
    }

    static class Impl implements A, B {
        @Override
        public String greet(String name) {
            return A.super.greet(name) + "+" + B.super.greet(name);
        }
    }

    static class OnlyA implements A {}

    public sealed abstract static class Shape permits Circle, Rect {
        public abstract int area();
    }
    public static final class Circle extends Shape {
        final int r;
        Circle(int r) { this.r = r; }
        public int area() { return r * r * 3; }
    }
    public non-sealed static class Rect extends Shape {
        final int w, h;
        Rect(int w, int h) { this.w = w; this.h = h; }
        public int area() { return w * h; }
    }

    public static void main(String[] args) {
        Impl imp = new Impl();
        A a = imp;
        B b = imp;
        System.out.println(a.greet("world"));
        System.out.println(b.choose(true) + "," + b.choose(false));
        System.out.println(new OnlyA().greet("solo"));
        System.out.println("static=" + A.add(3, 4));

        // JDK static interface methods (require InterfaceMethodref + v52 + StackMapTable!)
        List<String> list = List.of("one", "two", "three");
        Map<String, Integer> map = Map.of("k", 7);
        int sum = IntStream.range(1, 6).sum();
        Comparator<String> cmp = Comparator.comparingInt(String::length);
        System.out.println(list.size() + "," + map.get("k") + "," + sum + "," + (cmp.compare("a", "bbb") < 0));

        Shape s1 = new Circle(4);
        Shape s2 = new Rect(3, 5);
        System.out.println("areas=" + s1.area() + "," + s2.area());
    }
}
