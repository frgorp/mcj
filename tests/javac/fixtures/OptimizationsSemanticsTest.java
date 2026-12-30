public class OptimizationsSemanticsTest {
    static final int A = 10;
    static final int B = A * 3 + 5;
    static final String C = "A=" + A + ",B=" + B + ",ok=" + true + ",ch=" + 'X';
    static final float F_FROM_INT = 42;
    static final double D_FROM_INT = -7;

    static int sideCalls = 0;
    static int bump(int v) { sideCalls++; return v; }

    static int algebra(int x) {
        int r = (x + 0) + (0 + x) + (x - 0);
        r += (0 - x);
        r += (x * 1) + (1 * x) + (x / 1);
        r += (x * -1);
        r += (x * 8) + (16 * x);
        r += (x & -1) + (x | 0) + (x ^ 0);
        r += (x << 0) + (x >> 0) + (x >>> 0);
        r += ~(~x);
        r += -(-x);
        return r;
    }

    static int iincTest(int x) {
        x += 5;
        x -= 2;
        x += 200;
        x -= 500;
        x += 40000;
        return x;
    }

    public static void main(String[] args) {
        System.out.println(A + "," + B + "," + C + "," + F_FROM_INT + "," + D_FROM_INT);

        // Edge-case constant folding
        System.out.println((Integer.MIN_VALUE / -1) + "," + (Integer.MIN_VALUE % -1));
        System.out.println((Long.MIN_VALUE / -1L) + "," + (Long.MIN_VALUE % -1L));
        System.out.println((Integer.MAX_VALUE + 1) + "," + (Integer.MIN_VALUE - 1));
        System.out.println((int) Double.NaN + "," + (int) 1e20 + "," + (int) -1e20);
        System.out.println((long) 1e30 + "," + (long) -1e30);
        System.out.println(Double.doubleToRawLongBits(-0.0) == Double.doubleToRawLongBits(-0.0));
        System.out.println(Double.doubleToRawLongBits(-0.0) != Double.doubleToRawLongBits(0.0));
        System.out.println("flt=" + (1.5 + 2.25) + ",str=" + ("v=" + 1.5));

        // Final local const propagation
        final int k = 6;
        final String s = "hi";
        System.out.println((k * 7) + "," + (s + "!" + k));

        // Side effects preserved when multiplying by 0 / & 0 / % 1
        int z1 = bump(5) * 0;
        int z2 = 0 * bump(6);
        int z3 = bump(7) & 0;
        int z4 = bump(8) % 1;
        int z5 = bump(9) | -1;
        System.out.println(z1 + "," + z2 + "," + z3 + "," + z4 + "," + z5 + ",calls=" + sideCalls);

        // Algebraic & strength reduction
        System.out.println("alg=" + algebra(3) + "," + algebra(-5));
        System.out.println("iinc=" + iincTest(10));

        // Dead branch & boolean double-negation & LHS 0 comparisons
        boolean b = sideCalls > 0;
        System.out.println("bb=" + (!!b) + "," + (false && bump(1) > 0) + "," + (true || bump(2) > 0) + ",calls=" + sideCalls);
        int v = 5;
        System.out.println("cmp=" + (0 < v) + "," + (0 > v) + "," + (0 == v) + "," + (0 != v) + "," + (0 <= v) + "," + (0 >= v));

        // "" + char[] must NOT call String.valueOf(char[])!
        char[] ca = {'a', 'b', 'c'};
        String cs = "" + ca;
        System.out.println("charArrStartsWith=" + cs.startsWith("[C@"));
    }
}
