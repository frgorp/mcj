public class RecordsAndEnumsTest {
    interface Labeled {
        String label();
    }

    record Point(int x, int y) implements Labeled {
        static int count = 0;
        Point {
            if (x < 0) x = -x;
            if (y < 0) y = -y;
            count++;
        }
        Point() {
            this(0, 0);
        }
        public String label() { return "(" + x + "," + y + ")"; }
    }

    record AllTypes(boolean z, byte b, char c, short s, int i, long j, float f, double d, String str) {}

    record Empty() {}

    record VarRec(String tag, int... nums) {}

    enum Op {
        PLUS("+") { int apply(int a, int b) { return a + b; } },
        MINUS("-") { int apply(int a, int b) { return a - b; } },
        MUL("*") { int apply(int a, int b) { return a * b; } };

        final String sym;
        Op(String sym) { this.sym = sym; }
        abstract int apply(int a, int b);
    }

    enum Size {
        S, M, L(10);
        final int w;
        Size() { this(1); }
        Size(int w) { this.w = w; }
    }

    public static void main(String[] args) {
        Point p1 = new Point(-3, 4);
        Point p2 = new Point(3, -4);
        Point p3 = new Point();
        System.out.println(p1.toString() + "|" + p1.label() + "|eq=" + p1.equals(p2) + "|hc=" + (p1.hashCode() == p2.hashCode()) + "|neq=" + p1.equals(p3) + "|null=" + p1.equals(null) + "|cnt=" + Point.count);
        System.out.println("isRecord=" + (p1 instanceof Record));

        AllTypes a1 = new AllTypes(true, (byte) 1, 'A', (short) 2, 3, 4L, Float.NaN, -0.0, null);
        AllTypes a2 = new AllTypes(true, (byte) 1, 'A', (short) 2, 3, 4L, Float.NaN, +0.0, null);
        AllTypes a3 = new AllTypes(true, (byte) 1, 'A', (short) 2, 3, 4L, Float.NaN, -0.0, null);
        System.out.println("a1=" + a1);
        System.out.println("eqNaNZero=" + a1.equals(a2) + ",eqSame=" + a1.equals(a3) + ",hcSame=" + (a1.hashCode() == a3.hashCode()));

        Empty e1 = new Empty();
        Empty e2 = new Empty();
        System.out.println(e1 + "|eq=" + e1.equals(e2));

        VarRec vr = new VarRec("v", 10, 20, 30);
        System.out.println(vr.tag() + ":" + vr.nums().length + ":" + vr.nums()[2]);

        // Local record
        record Pair(String k, int v) {}
        Pair lp = new Pair("age", 30);
        System.out.println(lp + ":" + lp.equals(new Pair("age", 30)));

        // Enums with bodies & ctor chaining
        for (Op op : Op.values()) {
            System.out.println(op.name() + op.sym + "=" + op.apply(6, 2));
        }
        System.out.println(Size.S.w + "," + Size.M.w + "," + Size.L.w);
    }
}
