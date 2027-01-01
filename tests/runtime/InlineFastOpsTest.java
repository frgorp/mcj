import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.function.Consumer;
import java.util.function.Function;

public class InlineFastOpsTest {
    static class Base {
        final int v;
        Base(int v) { this.v = v; }
    }

    static class Sub extends Base {
        Sub(int v) { super(v * 2); }
    }

    interface Tag {
        int code();
    }

    static class Tagged extends Sub implements Tag {
        Tagged(int v) { super(v); }
        public int code() { return v + 1; }
    }

    static volatile Object sinkO;
    static volatile int sinkI;
    static volatile long sinkJ;

    static void check(boolean cond, String msg) {
        if (!cond) {
            throw new RuntimeException("FAIL: " + msg);
        }
    }

    static void checkTopLine(Throwable t, String method, int expectedLine) {
        StackTraceElement[] st = t.getStackTrace();
        check(st.length >= 1, method + ": empty trace");
        check("InlineFastOpsTest".equals(st[0].getClassName()), method + ": cls=" + st[0].getClassName());
        check(method.equals(st[0].getMethodName()), method + ": method=" + st[0].getMethodName());
        check(st[0].getLineNumber() == expectedLine,
              method + ": line=" + st[0].getLineNumber() + " want=" + expectedLine);
    }

    // Same-method try/catch around every inlined fast op (non-lazy method).
    static int tryCatchOps(int mode, int[] ia, Object[] oa, Object val, int idx, int a, int b, long la, long lb) {
        try {
            if (mode == 0) {
                return ia.length;
            }
            if (mode == 1) {
                return ia[idx];
            }
            if (mode == 2) {
                ia[idx] = a;
                return a;
            }
            if (mode == 3) {
                oa[idx] = val;
                return 3;
            }
            if (mode == 4) {
                return a / b;
            }
            if (mode == 5) {
                return a % b;
            }
            if (mode == 6) {
                return (int) (la / lb);
            }
            if (mode == 7) {
                return (int) (la % lb);
            }
            if (mode == 8) {
                String s = (String) val;
                return s == null ? 0 : s.length();
            }
            if (mode == 9) {
                Integer iv = (Integer) val;
                return iv == null ? 0 : iv.intValue();
            }
            if (mode == 10) {
                List<?> l = (List<?>) val;
                return l == null ? 0 : l.size();
            }
            if (mode == 11) {
                byte[] ba = (byte[]) val;
                return ba == null ? 0 : ba.length;
            }
            if (mode == 12) {
                String[] sa = (String[]) val;
                return sa == null ? 0 : sa.length;
            }
            return -99;
        } catch (NullPointerException e) {
            return 100 + e.getStackTrace()[0].getLineNumber();
        } catch (ArrayIndexOutOfBoundsException e) {
            return 200 + e.getStackTrace()[0].getLineNumber();
        } catch (ArrayStoreException e) {
            return 300 + e.getStackTrace()[0].getLineNumber();
        } catch (ArithmeticException e) {
            return 400 + e.getStackTrace()[0].getLineNumber();
        } catch (ClassCastException e) {
            return 500 + e.getStackTrace()[0].getLineNumber();
        }
    }

    // Nested try/catch/finally inside a synchronized method (must release monitor on unwind).
    static synchronized int syncThrowOrCompute(int mode, int[] ia, Object[] oa, Object val, int idx, int b, int[] flag) {
        try {
            if (mode == 0) return ia[idx] / b;
            if (mode == 1) {
                oa[idx] = val;
                return 7;
            }
            if (mode == 2) {
                String s = (String) val;
                return s.length();
            }
            return ia.length;
        } finally {
            flag[0]++;
        }
    }

    // Multi-dimensional aastore + boolean[]/byte[] + all primitive arrays inside a non-lazy method (with try/catch).
    static void checkArraysAndMultiDim() {
        byte[] ba = new byte[]{-128, -1, 0, 127};
        boolean[] za = new boolean[]{true, false};
        char[] ca = new char[]{'\u0000', '\uFFFF'};
        short[] sa = new short[]{-32768, 32767};
        long[] ja = new long[]{Long.MIN_VALUE, Long.MAX_VALUE};
        float[] fa = new float[]{-1.5f, 2.5f};
        double[] da = new double[]{-3.25, 4.75};
        try {
            check(ba[0] == -128 && ba[1] == -1 && ba[3] == 127, "baload byte");
            check(za[0] && !za[1], "baload bool");
            ba[2] = (byte) -42;
            za[1] = true;
            za[0] = false;
            check(ba[2] == -42 && !za[0] && za[1], "bastore");
            check(ca[1] == 65535 && sa[0] == -32768, "caload/saload");
            ca[0] = (char) 0x1ABCD;
            sa[1] = (short) -9;
            check(ca[0] == 0xABCD && sa[1] == -9, "castore/sastore");
            check(ja[0] == Long.MIN_VALUE && ja[1] == Long.MAX_VALUE, "laload");
            ja[0] = 99L;
            fa[0] = 7.5f;
            da[1] = -8.5;
            check(ja[0] == 99L && fa[0] == 7.5f && da[1] == -8.5, "j/f/d store");
        } catch (Throwable t) {
            throw new RuntimeException("unexpected: " + t, t);
        }

        // 2D and 3D covariant arrays: Object[][] <- String[][], Object[] <- String[].
        String[][] s2 = new String[2][1];
        Object[][] o2 = s2;
        o2[0] = new String[]{"ok"};
        o2[1] = null;
        check("ok".equals(s2[0][0]) && s2[1] == null, "2d aastore ok");
        boolean threw = false;
        try {
            o2[0] = new Integer[]{1};
        } catch (ArrayStoreException e) {
            threw = true;
        }
        check(threw, "2d aastore ase");

        // OOB beats ASE (JVMS order).
        threw = false;
        try {
            o2[5] = new Integer[]{1};
        } catch (ArrayIndexOutOfBoundsException e) {
            threw = true;
        }
        check(threw, "2d oob beats ase");

        // NPE beats OOB.
        Object[][] null2 = null;
        threw = false;
        try {
            null2[5] = new Integer[]{1};
        } catch (NullPointerException e) {
            threw = true;
        }
        check(threw, "2d npe beats oob");
    }

    static void checkInstanceofAndCasts() {
        StringBuilder sb = new StringBuilder("hi");
        StringBuffer sbuf = new StringBuffer("hi");
        Object[] samples = new Object[]{null, "abc", Integer.valueOf(7), sb, sbuf, new byte[2], new int[2], new ArrayList<>(), new Tagged(5)};
        for (int i = 0; i < samples.length; i++) {
            Object o = samples[i];
            check((o instanceof Object) == (o != null), "iof obj " + i);
            check((o instanceof String) == (i == 1), "iof str " + i);
            check((o instanceof Integer) == (i == 2), "iof int " + i);
            check((o instanceof StringBuilder) == (i == 3), "iof sb " + i);
            check((o instanceof StringBuffer) == (i == 4), "iof sbuf " + i);
            check((o instanceof CharSequence) == (i == 1 || i == 3 || i == 4), "iof cs " + i);
            check((o instanceof byte[]) == (i == 5), "iof byte[] " + i);
            check((o instanceof int[]) == (i == 6), "iof int[] " + i);
            check((o instanceof List) == (i == 7), "iof list " + i);
            check((o instanceof Base) == (i == 8), "iof base " + i);
            check((o instanceof Sub) == (i == 8), "iof sub " + i);
            check((o instanceof Tag) == (i == 8), "iof tag " + i);
        }

        // Map.Entry cast (builtin exact-class match when using McjMapEntryObj).
        Map<String, Integer> map = new HashMap<>();
        map.put("k", 12);
        int sum = 0;
        for (Object raw : map.entrySet()) {
            Map.Entry<?, ?> e = (Map.Entry<?, ?>) raw;
            sum += ((Integer) e.getValue()).intValue() + ((String) e.getKey()).length();
        }
        check(sum == 13, "map entry cast");
    }

    @SuppressWarnings({"unchecked", "rawtypes"})
    static void checkLambdaTypeAdapt() {
        // SAM taking Object -> concrete user class, superclass upcast, interface, builtin String, and null.
        int[] acc = new int[1];
        Consumer<Sub> cSub = s -> acc[0] += (s == null ? 0 : s.v);
        Consumer rawSub = cSub;
        rawSub.accept(null);
        rawSub.accept(new Sub(3));
        rawSub.accept(new Tagged(4));
        check(acc[0] == 14, "lambda sub acc=" + acc[0]);

        boolean threw = false;
        try {
            rawSub.accept(new Base(1));
        } catch (ClassCastException e) {
            threw = true;
        }
        check(threw, "lambda sub cce");

        Consumer<Tag> cTag = t -> acc[0] += t.code();
        Consumer rawTag = cTag;
        rawTag.accept(new Tagged(5));
        check(acc[0] == 25, "lambda tag acc=" + acc[0]);
        threw = false;
        try {
            rawTag.accept(new Sub(1));
        } catch (ClassCastException e) {
            threw = true;
        }
        check(threw, "lambda tag cce");

        Function<String, Integer> fStr = s -> s.length();
        Function rawStr = fStr;
        check(((Integer) rawStr.apply("hello")).intValue() == 5, "lambda str");
        threw = false;
        try {
            rawStr.apply(Integer.valueOf(1));
        } catch (ClassCastException e) {
            threw = true;
        }
        check(threw, "lambda str cce");
    }

    public static void main(String[] args) throws Exception {
        int[] ia = new int[]{10, 20, 30};
        String[] sa = new String[]{"a", "b"};
        Object[] oa = new Object[2];
        List<String> list = new ArrayList<>();
        list.add("x");

        // Non-throwing paths + MIN_VALUE / -1.
        check(tryCatchOps(0, ia, oa, null, 0, 0, 1, 0, 1) == 3, "len");
        check(tryCatchOps(1, ia, oa, null, 2, 0, 1, 0, 1) == 30, "iaload");
        check(tryCatchOps(2, ia, oa, null, 1, 55, 1, 0, 1) == 55 && ia[1] == 55, "iastore");
        check(tryCatchOps(3, ia, oa, "ok", 0, 0, 1, 0, 1) == 3 && "ok".equals(oa[0]), "aastore");
        check(tryCatchOps(4, ia, oa, null, 0, Integer.MIN_VALUE, -1, 0, 1) == Integer.MIN_VALUE, "idiv min");
        check(tryCatchOps(5, ia, oa, null, 0, Integer.MIN_VALUE, -1, 0, 1) == 0, "irem min");
        check(tryCatchOps(6, ia, oa, null, 0, 0, 1, Long.MIN_VALUE, -1L) == (int) Long.MIN_VALUE, "ldiv min");
        check(tryCatchOps(7, ia, oa, null, 0, 0, 1, Long.MIN_VALUE, -1L) == 0, "lrem min");
        check(tryCatchOps(8, ia, oa, null, 0, 0, 1, 0, 1) == 0, "cast str null");
        check(tryCatchOps(8, ia, oa, "abcd", 0, 0, 1, 0, 1) == 4, "cast str ok");
        check(tryCatchOps(9, ia, oa, Integer.valueOf(9), 0, 0, 1, 0, 1) == 9, "cast int ok");
        check(tryCatchOps(10, ia, oa, list, 0, 0, 1, 0, 1) == 1, "cast list ok");
        check(tryCatchOps(11, ia, oa, new byte[4], 0, 0, 1, 0, 1) == 4, "cast byte[] ok");
        check(tryCatchOps(12, ia, oa, sa, 0, 0, 1, 0, 1) == 2, "cast String[] ok");

        // Same-method try/catch paths with distinct line numbers per site.
        int r0 = tryCatchOps(0, null, oa, null, 0, 0, 1, 0, 1);
        int r1n = tryCatchOps(1, null, oa, null, 0, 0, 1, 0, 1);
        int r1o = tryCatchOps(1, ia, oa, null, -1, 0, 1, 0, 1);
        int r2o = tryCatchOps(2, ia, oa, null, 3, 1, 1, 0, 1);
        int r3a = tryCatchOps(3, ia, sa, Integer.valueOf(1), 0, 0, 1, 0, 1);
        int r3o = tryCatchOps(3, ia, sa, Integer.valueOf(1), 9, 0, 1, 0, 1);
        int r4 = tryCatchOps(4, ia, oa, null, 0, 5, 0, 0, 1);
        int r5 = tryCatchOps(5, ia, oa, null, 0, 5, 0, 0, 1);
        int r6 = tryCatchOps(6, ia, oa, null, 0, 0, 1, 5L, 0L);
        int r7 = tryCatchOps(7, ia, oa, null, 0, 0, 1, 5L, 0L);
        int r8 = tryCatchOps(8, ia, oa, Integer.valueOf(1), 0, 0, 1, 0, 1);
        int r9 = tryCatchOps(9, ia, oa, "no", 0, 0, 1, 0, 1);
        int r10 = tryCatchOps(10, ia, oa, "no", 0, 0, 1, 0, 1);
        int r11 = tryCatchOps(11, ia, oa, ia, 0, 0, 1, 0, 1);
        int r12 = tryCatchOps(12, ia, oa, oa, 0, 0, 1, 0, 1);
        check(r0 > 100 && r1n > r0 && r0 < 200 && r1n < 200, "npe lines: " + r0 + "," + r1n);
        check(r1o > 200 && r2o > r1o && r3o > r2o && r3o < 300, "oob lines: " + r1o + "," + r2o + "," + r3o);
        check(r3a > 300 && r3a < 400, "ase line: " + r3a);
        check(r4 > 400 && r5 > r4 && r6 > r5 && r7 > r6 && r7 < 500, "arith lines: " + r4 + "," + r5 + "," + r6 + "," + r7);
        check(r8 > 500 && r9 > r8 && r10 > r9 && r11 > r10 && r12 > r11, "cce lines");

        // Synchronized method unwind releases monitor and runs finally.
        int[] flag = new int[1];
        try { syncThrowOrCompute(0, ia, sa, null, 0, 0, flag); check(false, "sync div0"); } catch (ArithmeticException e) {}
        try { syncThrowOrCompute(0, ia, sa, null, 9, 1, flag); check(false, "sync oob"); } catch (ArrayIndexOutOfBoundsException e) {}
        try { syncThrowOrCompute(1, ia, sa, Integer.valueOf(1), 0, 1, flag); check(false, "sync ase"); } catch (ArrayStoreException e) {}
        try { syncThrowOrCompute(2, ia, sa, Integer.valueOf(1), 0, 1, flag); check(false, "sync cce"); } catch (ClassCastException e) {}
        try { syncThrowOrCompute(3, null, sa, null, 0, 1, flag); check(false, "sync npe"); } catch (NullPointerException e) {}
        check(flag[0] == 5, "sync finally count=" + flag[0]);
        // Verify another thread can acquire InlineFastOpsTest.class monitor (not leaked!).
        Thread t = new Thread(() -> {
            synchronized (InlineFastOpsTest.class) {
                flag[0] += 10;
            }
        });
        t.start();
        t.join();
        check(flag[0] == 15, "sync monitor released=" + flag[0]);

        checkArraysAndMultiDim();
        checkInstanceofAndCasts();
        checkLambdaTypeAdapt();

        System.out.println("INLINE_FAST_OPS_OK");
    }
}
