import java.util.Arrays;
import java.util.Comparator;

// Regression test for FR-32: all Java 9 overloads of Arrays.equals, Arrays.compare,
// Arrays.compareUnsigned, and Arrays.mismatch (2/3-arg and 6/7-arg range forms).
public final class ArraysRangeTest {
    private static void check(boolean cond, String msg) {
        if (!cond) {
            throw new AssertionError("FAIL: " + msg);
        }
    }

    private static void checkEq(int actual, int expected, String msg) {
        if (actual != expected) {
            throw new AssertionError("FAIL: " + msg + " (expected=" + expected + ", actual=" + actual + ")");
        }
    }

    private static void checkEq(boolean actual, boolean expected, String msg) {
        if (actual != expected) {
            throw new AssertionError("FAIL: " + msg + " (expected=" + expected + ", actual=" + actual + ")");
        }
    }

    private static final class CountingCmp implements Comparator<String> {
        int calls = 0;

        @Override
        public int compare(String a, String b) {
            calls++;
            if (a == null && b == null) return 0;
            if (a == null) return -1;
            if (b == null) return 1;
            return a.compareToIgnoreCase(b);
        }
    }

    private interface Action {
        void run();
    }

    private static void expectThrows(Class<?> ex, String msg, Action act) {
        try {
            act.run();
        } catch (Throwable t) {
            if (ex.isInstance(t)) {
                return;
            }
            throw new AssertionError("FAIL: " + msg + " (expected " + ex.getSimpleName()
                + ", got " + t.getClass().getSimpleName() + ": " + t.getMessage() + ")");
        }
        throw new AssertionError("FAIL: " + msg + " (expected " + ex.getSimpleName() + ", none thrown)");
    }

    private static void testBoolean() {
        boolean[] a = {false, true, false, true};
        boolean[] b = {true, true, false, false};
        checkEq(Arrays.equals(a, 1, 3, b, 1, 3), true, "Z eq range");
        checkEq(Arrays.equals(a, 0, 2, b, 0, 2), false, "Z eq range diff");
        checkEq(Arrays.equals(a, 2, 2, b, 4, 4), true, "Z eq empty");
        checkEq(Arrays.equals(a, 1, 3, b, 1, 2), false, "Z eq len");
        checkEq(Arrays.equals(a, 1, 3, a, 1, 3), true, "Z eq same");

        checkEq(Arrays.mismatch(a, a), -1, "Z mismatch same");
        checkEq(Arrays.mismatch(new boolean[]{true}, new boolean[]{true, false}), 1, "Z mismatch prefix");
        checkEq(Arrays.mismatch(a, b), 0, "Z mismatch 0");
        checkEq(Arrays.mismatch(a, 1, 3, b, 1, 3), -1, "Z mismatch range eq");
        checkEq(Arrays.mismatch(a, 1, 4, b, 1, 4), 2, "Z mismatch range diff");
        checkEq(Arrays.mismatch(a, 1, 3, b, 1, 4), 2, "Z mismatch range prefix");
        checkEq(Arrays.mismatch(a, 2, 2, b, 3, 3), -1, "Z mismatch range empty");

        checkEq(Arrays.compare((boolean[]) null, null), 0, "Z cmp null/null");
        checkEq(Arrays.compare((boolean[]) null, a), -1, "Z cmp null/non");
        checkEq(Arrays.compare(a, (boolean[]) null), 1, "Z cmp non/null");
        checkEq(Arrays.compare(a, a), 0, "Z cmp same");
        checkEq(Arrays.compare(a, b), -1, "Z cmp false<true");
        checkEq(Arrays.compare(b, a), 1, "Z cmp true>false");
        checkEq(Arrays.compare(a, 1, 3, b, 1, 3), 0, "Z cmp range eq");
        checkEq(Arrays.compare(a, 1, 4, b, 1, 2), 2, "Z cmp range len");
        checkEq(Arrays.compare(a, 1, 4, b, 1, 4), 1, "Z cmp range diff");
    }

    private static void testByte() {
        byte[] a = {9, -1, 0, 127, 4};
        byte[] b = {-5, -1, 0, -128, 7};
        checkEq(Arrays.equals(a, 1, 3, b, 1, 3), true, "B eq range");
        checkEq(Arrays.equals(a, 1, 4, b, 1, 4), false, "B eq range diff");
        checkEq(Arrays.equals(a, 5, 5, b, 0, 0), true, "B eq empty");

        checkEq(Arrays.mismatch(a, 1, 4, b, 1, 4), 2, "B mismatch range");
        checkEq(Arrays.mismatch(a, 1, 3, b, 1, 3), -1, "B mismatch range eq");
        checkEq(Arrays.mismatch(a, 1, 2, b, 1, 3), 1, "B mismatch range prefix");

        checkEq(Arrays.compare(new byte[]{-1}, new byte[]{0}), -1, "B cmp signed -1<0");
        checkEq(Arrays.compare(new byte[]{10}, new byte[]{3}), 7, "B cmp exact Byte.compare");
        checkEq(Arrays.compare(a, 1, 3, b, 1, 3), 0, "B cmp range eq");
        checkEq(Arrays.compare(a, 1, 4, b, 1, 4), 255, "B cmp range 127-(-128)");
        checkEq(Arrays.compare(a, 1, 2, b, 1, 3), -1, "B cmp range len");

        checkEq(Arrays.compareUnsigned((byte[]) null, null), 0, "Bu null/null");
        checkEq(Arrays.compareUnsigned((byte[]) null, a), -1, "Bu null/non");
        checkEq(Arrays.compareUnsigned(a, (byte[]) null), 1, "Bu non/null");
        checkEq(Arrays.compareUnsigned(new byte[]{-1}, new byte[]{0}), 255, "Bu -1 vs 0");
        checkEq(Arrays.compareUnsigned(new byte[]{Byte.MIN_VALUE}, new byte[]{Byte.MAX_VALUE}), 1, "Bu MIN vs MAX");
        checkEq(Arrays.compareUnsigned(a, 1, 3, b, 1, 3), 0, "Bu range eq");
        checkEq(Arrays.compareUnsigned(a, 1, 4, b, 1, 4), -1, "Bu range 127 vs 128");
        checkEq(Arrays.compareUnsigned(a, 1, 3, b, 1, 2), 1, "Bu range len");
    }

    private static void testCharAndShort() {
        char[] ca = {'x', 'a', '\uffff', 'z'};
        char[] cb = {'y', 'a', 0, 'z'};
        checkEq(Arrays.equals(ca, 1, 2, cb, 1, 2), true, "C eq range");
        checkEq(Arrays.equals(ca, 1, 3, cb, 1, 3), false, "C eq range diff");
        checkEq(Arrays.mismatch(ca, 1, 3, cb, 1, 3), 1, "C mismatch range");
        checkEq(Arrays.mismatch(ca, 1, 2, cb, 1, 2), -1, "C mismatch range eq");
        checkEq(Arrays.compare(ca, 1, 3, cb, 1, 3), 65535, "C cmp range unsigned");
        checkEq(Arrays.compare(new char[]{'a'}, new char[]{'a', 'b'}), -1, "C cmp prefix");

        short[] sa = {0, -1, 10, Short.MAX_VALUE};
        short[] sb = {5, -1, 10, Short.MIN_VALUE};
        checkEq(Arrays.equals(sa, 1, 3, sb, 1, 3), true, "S eq range");
        checkEq(Arrays.equals(sa, 1, 4, sb, 1, 4), false, "S eq range diff");
        checkEq(Arrays.mismatch(sa, sb), 0, "S mismatch");
        checkEq(Arrays.mismatch(sa, sa), -1, "S mismatch same");
        checkEq(Arrays.mismatch(sa, 1, 4, sb, 1, 4), 2, "S mismatch range");
        checkEq(Arrays.compare(new short[]{-1}, new short[]{0}), -1, "S cmp signed");
        checkEq(Arrays.compare(sa, 1, 4, sb, 1, 4), 65535, "S cmp range MAX-MIN");
        checkEq(Arrays.compareUnsigned(new short[]{-1}, new short[]{0}), 65535, "Su -1 vs 0");
        checkEq(Arrays.compareUnsigned(new short[]{Short.MIN_VALUE}, new short[]{Short.MAX_VALUE}), 1, "Su MIN vs MAX");
        checkEq(Arrays.compareUnsigned(sa, 1, 4, sb, 1, 4), -1, "Su range MAX vs MIN");
        checkEq(Arrays.compareUnsigned(sa, 1, 3, sb, 1, 3), 0, "Su range eq");
        checkEq(Arrays.compareUnsigned((short[]) null, sa), -1, "Su null/non");
    }

    private static void testIntAndLong() {
        int[] ia = {7, -1, Integer.MIN_VALUE, Integer.MAX_VALUE};
        int[] ib = {9, -1, Integer.MAX_VALUE, 0};
        checkEq(Arrays.equals(ia, 1, 2, ib, 1, 2), true, "I eq range");
        checkEq(Arrays.equals(ia, 1, 3, ib, 1, 3), false, "I eq range diff");
        checkEq(Arrays.mismatch(ia, 1, 3, ib, 1, 3), 1, "I mismatch range");
        checkEq(Arrays.compare(ia, 1, 3, ib, 1, 3), -1, "I cmp range MIN<MAX");
        checkEq(Arrays.compare(new int[]{1, 2, 3, 4}, new int[]{1}), 3, "I cmp len diff");
        checkEq(Arrays.compareUnsigned(new int[]{-1}, new int[]{0}), 1, "Iu -1>0");
        checkEq(Arrays.compareUnsigned(new int[]{Integer.MIN_VALUE}, new int[]{Integer.MAX_VALUE}), 1, "Iu MIN>MAX");
        checkEq(Arrays.compareUnsigned(ia, 1, 3, ib, 1, 3), 1, "Iu range MIN>MAX");
        checkEq(Arrays.compareUnsigned(ia, 1, 2, ib, 1, 2), 0, "Iu range eq");
        checkEq(Arrays.compareUnsigned((int[]) null, ia), -1, "Iu null/non");

        long[] la = {1L, -1L, Long.MIN_VALUE, Long.MAX_VALUE};
        long[] lb = {2L, -1L, Long.MAX_VALUE, 0L};
        checkEq(Arrays.equals(la, 1, 2, lb, 1, 2), true, "J eq range");
        checkEq(Arrays.equals(la, 1, 3, lb, 1, 3), false, "J eq range diff");
        checkEq(Arrays.mismatch(la, 1, 3, lb, 1, 3), 1, "J mismatch range");
        checkEq(Arrays.compare(la, 1, 3, lb, 1, 3), -1, "J cmp range MIN<MAX");
        checkEq(Arrays.compareUnsigned(new long[]{-1L}, new long[]{0L}), 1, "Ju -1>0");
        checkEq(Arrays.compareUnsigned(new long[]{Long.MIN_VALUE}, new long[]{Long.MAX_VALUE}), 1, "Ju MIN>MAX");
        checkEq(Arrays.compareUnsigned(la, 1, 3, lb, 1, 3), 1, "Ju range MIN>MAX");
        checkEq(Arrays.compareUnsigned(la, 1, 2, lb, 1, 2), 0, "Ju range eq");
        checkEq(Arrays.compareUnsigned(la, (long[]) null), 1, "Ju non/null");
    }

    private static void testFloatAndDouble() {
        float nan1 = Float.intBitsToFloat(0x7fc00001);
        float nan2 = Float.intBitsToFloat(0x7fc00002);
        float[] fa = {nan1, -0.0f, Float.POSITIVE_INFINITY, nan2};
        float[] fb = {nan2, -0.0f, Float.POSITIVE_INFINITY, Float.NaN};
        float[] fc = {nan1, +0.0f, Float.POSITIVE_INFINITY, nan1};
        checkEq(Arrays.equals(fa, 0, 4, fb, 0, 4), true, "F eq NaN canonical");
        checkEq(Arrays.equals(fa, 0, 2, fc, 0, 2), false, "F eq -0.0 != +0.0");
        checkEq(Arrays.mismatch(fa, fb), -1, "F mismatch NaN canonical");
        checkEq(Arrays.mismatch(fa, fc), 1, "F mismatch -0.0 vs +0.0");
        checkEq(Arrays.mismatch(fa, 1, 3, fc, 1, 3), 0, "F mismatch range -0.0 vs +0.0");
        checkEq(Arrays.mismatch(fa, 2, 4, fb, 2, 4), -1, "F mismatch range eq");
        checkEq(Arrays.compare(fa, fb), 0, "F cmp NaN canonical");
        checkEq(Arrays.compare(fa, 1, 2, fc, 1, 2), -1, "F cmp -0.0 < +0.0");
        checkEq(Arrays.compare(fa, 0, 1, fa, 2, 3), 1, "F cmp NaN > +Inf");

        double dnan1 = Double.longBitsToDouble(0x7ff8000000000001L);
        double dnan2 = Double.longBitsToDouble(0x7ff8000000000002L);
        double[] da = {dnan1, -0.0d, Double.POSITIVE_INFINITY, dnan2};
        double[] db = {dnan2, -0.0d, Double.POSITIVE_INFINITY, Double.NaN};
        double[] dc = {dnan1, +0.0d, Double.POSITIVE_INFINITY, dnan1};
        checkEq(Arrays.equals(da, 0, 4, db, 0, 4), true, "D eq NaN canonical");
        checkEq(Arrays.equals(da, 0, 2, dc, 0, 2), false, "D eq -0.0 != +0.0");
        checkEq(Arrays.mismatch(da, db), -1, "D mismatch NaN canonical");
        checkEq(Arrays.mismatch(da, dc), 1, "D mismatch -0.0 vs +0.0");
        checkEq(Arrays.mismatch(da, 1, 3, dc, 1, 3), 0, "D mismatch range -0.0 vs +0.0");
        checkEq(Arrays.compare(da, db), 0, "D cmp NaN canonical");
        checkEq(Arrays.compare(da, 1, 2, dc, 1, 2), -1, "D cmp -0.0 < +0.0");
        checkEq(Arrays.compare(da, 0, 1, da, 2, 3), 1, "D cmp NaN > +Inf");
    }

    private static void testObjectsAndComparators() {
        String[] a = {"x", new String("hello"), null, "WORLD"};
        String[] b = {"y", new String("hello"), null, "WORLD"};
        String[] c = {"z", "HELLO", null, "world"};
        checkEq(Arrays.equals(a, 1, 4, b, 1, 4), true, "Obj eq range");
        checkEq(Arrays.equals(a, 1, 4, c, 1, 4), false, "Obj eq range diff");
        checkEq(Arrays.equals(a, 2, 3, b, 2, 3), true, "Obj eq range nulls");
        checkEq(Arrays.mismatch(a, 1, 4, b, 1, 4), -1, "Obj mismatch range eq");
        checkEq(Arrays.mismatch(a, 1, 4, c, 1, 4), 0, "Obj mismatch range diff");
        checkEq(Arrays.mismatch(a, 2, 4, c, 2, 4), 1, "Obj mismatch range null eq");

        // Comparable[] compare (null-first)
        checkEq(Arrays.compare((String[]) null, null), 0, "Cmpbl null/null");
        checkEq(Arrays.compare((String[]) null, a), -1, "Cmpbl null/non");
        checkEq(Arrays.compare(a, (String[]) null), 1, "Cmpbl non/null");
        checkEq(Arrays.compare(a, 1, 4, b, 1, 4), 0, "Cmpbl range eq");
        check(Arrays.compare(a, 2, 3, a, 1, 2) < 0, "Cmpbl null < non-null");
        check(Arrays.compare(a, 1, 2, a, 2, 3) > 0, "Cmpbl non-null > null");
        checkEq(Arrays.compare(a, 2, 3, b, 2, 3), 0, "Cmpbl null == null");
        checkEq(Arrays.compare(a, 1, 2, b, 1, 4), -2, "Cmpbl range prefix len");

        // Comparator overloads + exact JDK 17 short-circuit behavior
        CountingCmp cmp = new CountingCmp();
        checkEq(Arrays.equals(a, a, cmp), true, "Cmp eq3 same array");
        checkEq(cmp.calls, 0, "Cmp eq3 same array does not call cmp");

        cmp.calls = 0;
        String shared = "SAME";
        String[] s1 = {shared, null};
        String[] s2 = {shared, null};
        checkEq(Arrays.equals(s1, s2, cmp), true, "Cmp eq3 shared elems");
        checkEq(cmp.calls, 2, "Cmp eq3 calls cmp even when e1==e2");

        cmp.calls = 0;
        checkEq(Arrays.equals(s1, 0, 2, s1, 0, 2, cmp), true, "Cmp eq7 same slice");
        checkEq(cmp.calls, 2, "Cmp eq7 calls cmp even when a==b && af==bf");

        checkEq(Arrays.equals(a, 1, 4, c, 1, 4, cmp), true, "Cmp eq7 ignoreCase");
        checkEq(Arrays.equals(a, 0, 2, c, 0, 2, cmp), false, "Cmp eq7 diff");

        cmp.calls = 0;
        checkEq(Arrays.compare(s1, s2, cmp), 0, "Cmp cmp3 shared elems");
        checkEq(cmp.calls, 0, "Cmp cmp3 skips cmp when e1==e2");
        checkEq(Arrays.compare((String[]) null, s1, cmp), -1, "Cmp cmp3 null/non");
        checkEq(Arrays.compare(a, 1, 4, c, 1, 4, cmp), 0, "Cmp cmp7 ignoreCase eq");
        checkEq(Arrays.compare(a, 1, 2, c, 1, 4, cmp), -2, "Cmp cmp7 len");
        check(Arrays.compare(a, 0, 1, c, 0, 1, cmp) < 0, "Cmp cmp7 x < z");

        cmp.calls = 0;
        checkEq(Arrays.mismatch(s1, s1, cmp), -1, "Cmp mm3 same");
        checkEq(cmp.calls, 0, "Cmp mm3 same skips cmp");
        checkEq(Arrays.mismatch(s1, s2, cmp), -1, "Cmp mm3 shared");
        checkEq(cmp.calls, 0, "Cmp mm3 skips e1==e2");
        checkEq(Arrays.mismatch(a, 1, 4, c, 1, 4, cmp), -1, "Cmp mm7 ignoreCase eq");
        checkEq(Arrays.mismatch(a, 1, 4, c, 1, 3, cmp), 2, "Cmp mm7 prefix");
        checkEq(Arrays.mismatch(a, 0, 2, c, 0, 2, cmp), 0, "Cmp mm7 diff");
    }

    private static void testExceptionsAndOrder() {
        final byte[] b = {1, 2, 3};
        final String[] s = {"a", "b"};
        final Comparator<String> cmp = new CountingCmp();

        // Null checks on 6-arg
        expectThrows(NullPointerException.class, "B eq null a", new Action() {
            public void run() { Arrays.equals((byte[]) null, 0, 0, b, 0, 0); }
        });
        expectThrows(NullPointerException.class, "B eq null b", new Action() {
            public void run() { Arrays.equals(b, 0, 0, (byte[]) null, 0, 0); }
        });
        expectThrows(NullPointerException.class, "B cmp range null a", new Action() {
            public void run() { Arrays.compare((byte[]) null, 0, 0, b, 0, 0); }
        });
        expectThrows(NullPointerException.class, "B cmpU range null b", new Action() {
            public void run() { Arrays.compareUnsigned(b, 0, 0, (byte[]) null, 0, 0); }
        });
        expectThrows(NullPointerException.class, "B mm null a", new Action() {
            public void run() { Arrays.mismatch((byte[]) null, b); }
        });
        expectThrows(NullPointerException.class, "B mm range null b", new Action() {
            public void run() { Arrays.mismatch(b, 0, 0, (byte[]) null, 0, 0); }
        });

        // a's range is checked BEFORE b's null check (OpenJDK 17 parity)
        expectThrows(IllegalArgumentException.class, "B eq bad a range before null b", new Action() {
            public void run() { Arrays.equals(b, 2, 1, (byte[]) null, 0, 0); }
        });
        expectThrows(ArrayIndexOutOfBoundsException.class, "B eq oob a range before null b", new Action() {
            public void run() { Arrays.equals(b, -1, 0, (byte[]) null, 0, 0); }
        });
        expectThrows(IllegalArgumentException.class, "B mm bad a range before null b", new Action() {
            public void run() { Arrays.mismatch(b, 2, 1, (byte[]) null, 0, 0); }
        });
        expectThrows(IllegalArgumentException.class, "B cmp bad a range before null b", new Action() {
            public void run() { Arrays.compare(b, 2, 1, (byte[]) null, 0, 0); }
        });
        expectThrows(IllegalArgumentException.class, "B cmpU bad a range before null b", new Action() {
            public void run() { Arrays.compareUnsigned(b, 2, 1, (byte[]) null, 0, 0); }
        });

        // from > to -> IAE takes precedence over from < 0 / to > len -> AIOOBE
        expectThrows(IllegalArgumentException.class, "B eq -1 > -2 is IAE", new Action() {
            public void run() { Arrays.equals(b, -1, -2, b, 0, 0); }
        });
        expectThrows(ArrayIndexOutOfBoundsException.class, "B eq to > len is AIOOBE", new Action() {
            public void run() { Arrays.equals(b, 0, 4, b, 0, 0); }
        });
        expectThrows(ArrayIndexOutOfBoundsException.class, "B eq b oob", new Action() {
            public void run() { Arrays.equals(b, 0, 1, b, 0, 4); }
        });
        expectThrows(IllegalArgumentException.class, "B eq b from>to", new Action() {
            public void run() { Arrays.equals(b, 0, 1, b, 2, 1); }
        });

        // cmp is checked BEFORE a/b null & BEFORE a's range!
        expectThrows(NullPointerException.class, "Cmp eq3 null cmp on null arrays", new Action() {
            public void run() { Arrays.equals((String[]) null, null, null); }
        });
        expectThrows(NullPointerException.class, "Cmp eq7 null cmp before bad a range", new Action() {
            public void run() { Arrays.equals(s, 2, 1, s, 0, 0, null); }
        });
        expectThrows(NullPointerException.class, "Cmp cmp3 null cmp on null arrays", new Action() {
            public void run() { Arrays.compare((String[]) null, null, null); }
        });
        expectThrows(NullPointerException.class, "Cmp cmp7 null cmp before bad a range", new Action() {
            public void run() { Arrays.compare(s, 2, 1, s, 0, 0, null); }
        });
        expectThrows(NullPointerException.class, "Cmp mm3 null cmp before null a", new Action() {
            public void run() { Arrays.mismatch((String[]) null, null, null); }
        });
        expectThrows(NullPointerException.class, "Cmp mm7 null cmp before bad a range", new Action() {
            public void run() { Arrays.mismatch(s, 2, 1, s, 0, 0, null); }
        });
        // With valid cmp, a's range checked before null b
        expectThrows(IllegalArgumentException.class, "Cmp eq7 bad a range before null b", new Action() {
            public void run() { Arrays.equals(s, 2, 1, (String[]) null, 0, 0, cmp); }
        });
    }

    public static void main(String[] argv) {
        testBoolean();
        testByte();
        testCharAndShort();
        testIntAndLong();
        testFloatAndDouble();
        testObjectsAndComparators();
        testExceptionsAndOrder();
        System.out.println("ARRAYS_RANGE_OK");
    }
}
