package test;

public class CoreTest {
    static int staticCounter = 10;
    private int value;

    public CoreTest(int v) {
        this.value = v;
    }

    public int add(int x) {
        return this.value + x;
    }

    static int fib(int n) {
        if (n <= 1) return n;
        return fib(n - 1) + fib(n - 2);
    }

    static String switchTest(int k) {
        switch (k) {
            case 1: return "one";
            case 2: return "two";
            case 3: return "three";
            default: return "other";
        }
    }

    static int stringSwitch(String s) {
        switch (s) {
            case "alpha": return 100;
            case "beta": return 200;
            default: return -1;
        }
    }

    public static void main(String[] args) {
        // Arithmetic, loops, arrays
        int sum = 0;
        int[] arr = {1, 2, 3, 4, 5};
        for (int x : arr) {
            sum += x;
        }
        if (sum != 15) throw new RuntimeException("for-each sum failed: " + sum);

        // Recursion
        int f10 = fib(10);
        if (f10 != 55) throw new RuntimeException("fib(10) failed: " + f10);

        // Objects, fields, methods
        CoreTest ct = new CoreTest(32);
        if (ct.add(staticCounter) != 42) throw new RuntimeException("add failed");

        // Switch int + String
        if (!switchTest(2).equals("two")) throw new RuntimeException("switchTest failed");
        if (stringSwitch("beta") != 200) throw new RuntimeException("stringSwitch failed");

        // Long / double / bitwise
        long big = 10000000000L;
        big = (big >> 1) + 5L;
        if (big != 5000000005L) throw new RuntimeException("long failed: " + big);

        double d = 3.5 * 2.0 + 0.5;
        if (d != 7.5) throw new RuntimeException("double failed: " + d);

        // Try / catch / finally
        int caught = 0;
        try {
            if (sum > 0) throw new IllegalStateException("boom");
        } catch (IllegalStateException e) {
            caught = e.getMessage().equals("boom") ? 1 : -1;
        } finally {
            caught += 10;
        }
        if (caught != 11) throw new RuntimeException("try/catch/finally failed: " + caught);

        System.out.println("CORE_OK:" + sum + ":" + f10 + ":" + ct.add(staticCounter) + ":" + caught);
    }
}
