import java.lang.invoke.MethodHandles;
import java.lang.invoke.VarHandle;
import java.lang.invoke.WrongMethodTypeException;
import java.nio.ByteOrder;

/**
 * Regression test for VarHandle signature-polymorphic widening (JLS 5.1.2 /
 * MethodHandle.asType) and reference/array/expected-value type checks.
 * Covers the Caffeine BBHeader$ReadAndWriteCounterRef constructor pattern:
 * WRITE.setOpaque(this, 1) on a volatile long field.
 */
public class Fr49VarHandleTest {
    abstract static class CounterHeader {
        static final VarHandle WRITE;
        volatile long writeCounter = 0x1234_5678_9ABC_DEF0L;

        static {
            try {
                WRITE = MethodHandles.lookup()
                        .findVarHandle(CounterHeader.class, "writeCounter", long.class);
            } catch (ReflectiveOperationException e) {
                throw new ExceptionInInitializerError(e);
            }
        }

        CounterHeader() {
            // Exact Caffeine pattern: int literal passed to volatile long VarHandle.
            WRITE.setOpaque(this, 1);
        }
    }

    static final class RingNode extends CounterHeader {
        final Object[] buf = new Object[4];

        RingNode(Object first) {
            buf[0] = first;
        }
    }

    static class BaseHolder {
        volatile long baseLong = 0x0102_0304_0506_0708L;
        static volatile long staticBaseLong = 0x7FFF_0000_0000_0001L;
    }

    static final class SubHolder extends BaseHolder {}

    static volatile long sLong = 0x1111_2222_3333_4444L;
    static volatile int sInt = -99;
    static volatile float sFloat = -1.0f;
    static volatile double sDouble = -1.0;
    static volatile String sStr = "init";
    static final long sFinalLong = 123L;

    volatile boolean z = true;
    volatile byte b = -7;
    volatile char c = '\uFFFF';
    volatile short s = -300;
    volatile int i = -42;
    volatile long l = 0x1234_5678_9ABC_DEF0L;
    volatile float f = 0.0f;
    volatile double d = 0.0;
    volatile String str = "a";
    volatile CharSequence cs = "seq";
    final long finalLong = 777L;

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static void expectWmt(String msg, Runnable r) {
        try {
            r.run();
        } catch (WrongMethodTypeException | IllegalArgumentException expected) {
            return;
        } catch (Throwable t) {
            throw new AssertionError("FAIL: " + msg + " threw unexpected " + t, t);
        }
        throw new AssertionError("FAIL: " + msg + " did not throw");
    }

    private static void expectCce(String msg, Runnable r) {
        try {
            r.run();
        } catch (ClassCastException expected) {
            return;
        } catch (Throwable t) {
            throw new AssertionError("FAIL: " + msg + " threw unexpected " + t, t);
        }
        throw new AssertionError("FAIL: " + msg + " did not throw CCE");
    }

    private static void expectAse(String msg, Runnable r) {
        try {
            r.run();
        } catch (ArrayStoreException expected) {
            return;
        } catch (Throwable t) {
            throw new AssertionError("FAIL: " + msg + " threw unexpected " + t, t);
        }
        throw new AssertionError("FAIL: " + msg + " did not throw ASE");
    }

    private static void expectUoe(String msg, Runnable r) {
        try {
            r.run();
        } catch (UnsupportedOperationException expected) {
            return;
        } catch (Throwable t) {
            throw new AssertionError("FAIL: " + msg + " threw unexpected " + t, t);
        }
        throw new AssertionError("FAIL: " + msg + " did not throw UOE");
    }

    public static void main(String[] args) throws Throwable {
        // 1. Exact Caffeine BBHeader$ReadAndWriteCounterRef.<init> pattern (plain/opaque/release/volatile).
        RingNode rn = new RingNode("item");
        check(rn.writeCounter == 1L, "CounterHeader ctor setOpaque(this, 1) overwrites all 64 bits");
        CounterHeader.WRITE.set(rn, -1);
        check(rn.writeCounter == -1L, "long set(int -1) sign-extends");
        CounterHeader.WRITE.setRelease(rn, Integer.MIN_VALUE);
        check(rn.writeCounter == -2147483648L, "long setRelease(INT_MIN)");
        CounterHeader.WRITE.setVolatile(rn, Integer.MAX_VALUE);
        check(rn.writeCounter == 2147483647L, "long setVolatile(INT_MAX)");
        CounterHeader.WRITE.setOpaque(rn, 0);
        check(rn.writeCounter == 0L, "long setOpaque(0)");

        MethodHandles.Lookup lk = MethodHandles.lookup();
        Fr49VarHandleTest o = new Fr49VarHandleTest();
        VarHandle vhZ = lk.findVarHandle(Fr49VarHandleTest.class, "z", boolean.class);
        VarHandle vhB = lk.findVarHandle(Fr49VarHandleTest.class, "b", byte.class);
        VarHandle vhC = lk.findVarHandle(Fr49VarHandleTest.class, "c", char.class);
        VarHandle vhS = lk.findVarHandle(Fr49VarHandleTest.class, "s", short.class);
        VarHandle vhI = lk.findVarHandle(Fr49VarHandleTest.class, "i", int.class);
        VarHandle vhL = lk.findVarHandle(Fr49VarHandleTest.class, "l", long.class);
        VarHandle vhF = lk.findVarHandle(Fr49VarHandleTest.class, "f", float.class);
        VarHandle vhD = lk.findVarHandle(Fr49VarHandleTest.class, "d", double.class);
        VarHandle vhStr = lk.findVarHandle(Fr49VarHandleTest.class, "str", String.class);
        VarHandle vhCs = lk.findVarHandle(Fr49VarHandleTest.class, "cs", CharSequence.class);
        VarHandle vhFinL = lk.findVarHandle(Fr49VarHandleTest.class, "finalLong", long.class);

        VarHandle vhSL = lk.findStaticVarHandle(Fr49VarHandleTest.class, "sLong", long.class);
        VarHandle vhSI = lk.findStaticVarHandle(Fr49VarHandleTest.class, "sInt", int.class);
        VarHandle vhSF = lk.findStaticVarHandle(Fr49VarHandleTest.class, "sFloat", float.class);
        VarHandle vhSD = lk.findStaticVarHandle(Fr49VarHandleTest.class, "sDouble", double.class);
        VarHandle vhSStr = lk.findStaticVarHandle(Fr49VarHandleTest.class, "sStr", String.class);
        VarHandle vhSFinL = lk.findStaticVarHandle(Fr49VarHandleTest.class, "sFinalLong", long.class);

        // 2. Sub-word and int widening into instance/static/array/byte-view long, float, double.
        vhL.setOpaque(o, (byte) -2);
        check(o.l == -2L, "long setOpaque(byte -2)");
        vhL.setOpaque(o, (short) -3);
        check(o.l == -3L, "long setOpaque(short -3)");
        vhL.setOpaque(o, '\uFFFF');
        check(o.l == 65535L, "long setOpaque(char 0xFFFF) zero-extends");
        vhL.set(o, 0x1_0000_0001L);
        vhL.set(o, 5);
        check(o.l == 5L, "long set(int 5) clears high 32 bits");

        vhF.set(o, -13);
        check(o.f == -13.0f, "float set(int)");
        vhF.setRelease(o, 42L);
        check(o.f == 42.0f, "float setRelease(long)");
        vhD.setOpaque(o, -17);
        check(o.d == -17.0, "double setOpaque(int)");
        vhD.setVolatile(o, 123_456_789_012L);
        check(o.d == 123_456_789_012.0, "double setVolatile(long)");

        vhSL.setOpaque(-7);
        check(sLong == -7L, "static long setOpaque(int)");
        vhSF.setVolatile(9);
        check(sFloat == 9.0f, "static float setVolatile(int)");
        vhSD.setRelease(19L);
        check(sDouble == 19.0, "static double setRelease(long)");

        long[] la = new long[] { 0xAAAA_BBBB_CCCC_DDDDL, 0L };
        VarHandle vhLA = MethodHandles.arrayElementVarHandle(long[].class);
        vhLA.setRelease(la, 0, -5);
        check(la[0] == -5L, "long[] setRelease(int -5)");
        vhLA.setOpaque(la, 1, '\uABCD');
        check(la[1] == 0xABCDL, "long[] setOpaque(char)");

        float[] fa = new float[1];
        double[] da = new double[1];
        MethodHandles.arrayElementVarHandle(float[].class).set(fa, 0, 7);
        MethodHandles.arrayElementVarHandle(double[].class).set(da, 0, -11L);
        check(fa[0] == 7.0f && da[0] == -11.0, "float[]/double[] widened set");

        byte[] raw = new byte[24];
        VarHandle bvLBe = MethodHandles.byteArrayViewVarHandle(long[].class, ByteOrder.BIG_ENDIAN);
        VarHandle bvLLe = MethodHandles.byteArrayViewVarHandle(long[].class, ByteOrder.LITTLE_ENDIAN);
        VarHandle bvFLe = MethodHandles.byteArrayViewVarHandle(float[].class, ByteOrder.LITTLE_ENDIAN);
        VarHandle bvDLe = MethodHandles.byteArrayViewVarHandle(double[].class, ByteOrder.LITTLE_ENDIAN);
        bvLBe.set(raw, 1, -2);
        check((long) bvLBe.get(raw, 1) == -2L, "byteArrayView BE long set(int -2)");
        bvLLe.set(raw, 2, 0x01020304);
        check((long) bvLLe.get(raw, 2) == 0x01020304L, "byteArrayView LE long set(int)");
        bvFLe.set(raw, 0, 3);
        check(Float.intBitsToFloat((int) MethodHandles.byteArrayViewVarHandle(int[].class, ByteOrder.LITTLE_ENDIAN).get(raw, 0)) == 3.0f,
              "byteArrayView LE float set(int)");
        bvDLe.set(raw, 8, -5L);
        check(Double.longBitsToDouble((long) bvLLe.get(raw, 8)) == -5.0,
              "byteArrayView LE double set(long)");

        // 3. Widening get returns (byte/char/short/int -> long); boolean -> long still rejected.
        check((long) vhB.get(o) == -7L, "(long) byte.get()");
        check((long) vhC.getOpaque(o) == 65535L, "(long) char.getOpaque() zero-extends");
        check((long) vhS.getAcquire(o) == -300L, "(long) short.getAcquire()");
        check((long) vhI.getVolatile(o) == -42L, "(long) int.getVolatile()");
        check((long) vhSI.get() == -99L, "(long) static int.get()");
        int[] ia = new int[] { -123 };
        short[] sha = new short[] { -45 };
        char[] cha = new char[] { '\uFFFE' };
        byte[] bya = new byte[] { -9 };
        check((long) MethodHandles.arrayElementVarHandle(int[].class).get(ia, 0) == -123L, "(long) int[].get()");
        check((long) MethodHandles.arrayElementVarHandle(short[].class).get(sha, 0) == -45L, "(long) short[].get()");
        check((long) MethodHandles.arrayElementVarHandle(char[].class).get(cha, 0) == 65534L, "(long) char[].get()");
        check((long) MethodHandles.arrayElementVarHandle(byte[].class).get(bya, 0) == -9L, "(long) byte[].get()");
        VarHandle bvSBe = MethodHandles.byteArrayViewVarHandle(short[].class, ByteOrder.BIG_ENDIAN);
        bvSBe.set(raw, 16, (short) -12);
        check((long) bvSBe.get(raw, 16) == -12L, "(long) byteArrayView BE short.get()");

        expectWmt("(long) boolean.get()", () -> {
            long x = (long) vhZ.get(o);
            if (x == 999L) System.out.print("");
        });
        expectWmt("(int) long.get()", () -> {
            int x = (int) vhL.get(o);
            if (x == 999) System.out.print("");
        });
        expectWmt("int.set(long)", () -> vhI.set(o, 1L));
        expectWmt("static int.set(long)", () -> vhSI.set(1L));
        expectWmt("int[].set(long)", () -> MethodHandles.arrayElementVarHandle(int[].class).set(ia, 0, 1L));
        expectWmt("ref.set(int)", () -> vhStr.set(o, 1));
        expectWmt("ref.set(long)", () -> vhStr.set(o, 1L));

        // 4. Widening CAS on long fields/arrays (must compare all 64 bits, not truncate).
        o.l = 0x1_0000_0005L;
        check(!vhL.compareAndSet(o, 5, 6) && o.l == 0x1_0000_0005L,
              "long CAS(int, int) compares full 64 bits");
        o.l = -1L;
        check(vhL.compareAndSet(o, -1, 42) && o.l == 42L, "long CAS(-1, 42) sign-extends");
        check(vhL.weakCompareAndSet(o, 42, -9) || vhL.compareAndSet(o, 42, -9), "long weakCAS/CAS");
        check(o.l == -9L, "long CAS result -9");

        sLong = -7L;
        check(vhSL.compareAndSet(-7, 15) && sLong == 15L, "static long CAS(-7, 15)");
        la[0] = 0x2_0000_0003L;
        check(!vhLA.compareAndSet(la, 0, 3, 4) && la[0] == 0x2_0000_0003L,
              "long[] CAS compares full 64 bits");
        la[0] = -3L;
        check(vhLA.compareAndSet(la, 0, -3, 8) && la[0] == 8L, "long[] CAS(-3, 8)");

        expectUoe("final long set(int)", () -> vhFinL.setOpaque(o, 1));
        expectUoe("final long CAS(int, int)", () -> vhFinL.compareAndSet(o, 777, 1));
        expectUoe("static final long set(int)", () -> vhSFinL.setOpaque(1));
        expectUoe("static final long CAS(int, int)", () -> vhSFinL.compareAndSet(123, 1));
        expectUoe("byteArrayView long CAS(int, int)", () -> bvLLe.compareAndSet(raw, 0, 0, 1));

        // 5. Return-narrowing atomic ops on long must remain rejected.
        expectWmt("long CAE(int, int)->int", () -> {
            int x = (int) vhL.compareAndExchange(o, -9, 0);
            if (x == 999) System.out.print("");
        });
        expectWmt("long getAndSet(int)->int", () -> {
            int x = (int) vhL.getAndSet(o, 0);
            if (x == 999) System.out.print("");
        });
        expectWmt("long getAndAdd(int)->int", () -> {
            int x = (int) vhL.getAndAdd(o, 1);
            if (x == 999) System.out.print("");
        });
        expectWmt("long getAndBitwiseOr(int)->int", () -> {
            int x = (int) vhL.getAndBitwiseOr(o, 1);
            if (x == 999) System.out.print("");
        });
        expectWmt("int[] CAS(long, long)", () -> MethodHandles.arrayElementVarHandle(int[].class).compareAndSet(ia, 0, 0L, 1L));
        expectWmt("long[] CAS(int, int) via 2-arg instance shape", () -> vhLA.compareAndSet((Object) la, 0, 1));

        // 6. Inherited instance/static fields and receiver type check.
        VarHandle vhSubBaseL = lk.findVarHandle(SubHolder.class, "baseLong", long.class);
        SubHolder sub = new SubHolder();
        vhSubBaseL.setOpaque(sub, 99);
        check(sub.baseLong == 99L, "inherited long field setOpaque(int)");
        expectCce("SubHolder VarHandle rejects BaseHolder", () -> vhSubBaseL.setOpaque((Object) new BaseHolder(), 1));
        VarHandle vhSubStaticL = lk.findStaticVarHandle(SubHolder.class, "staticBaseLong", long.class);
        vhSubStaticL.setVolatile(-12);
        check(BaseHolder.staticBaseLong == -12L, "inherited static long field setVolatile(int)");

        // 7. Reference CAS/CAE null handling, interface assignability, and expected-value CCE.
        check(vhStr.compareAndSet(o, "a", null) && o.str == null, "ref CAS to null");
        check(vhStr.compareAndSet(o, null, "b") && "b".equals(o.str), "ref CAS from null");
        check(vhCs.compareAndSet(o, "seq", new StringBuilder("sb")) && "sb".contentEquals(o.cs),
              "interface ref CAS subclass");
        expectCce("ref CAS wrong expected type", () -> vhStr.compareAndSet(o, (Object) Integer.valueOf(1), "c"));
        expectCce("ref CAS wrong new type when mismatch", () -> vhStr.compareAndSet(o, "nope", (Object) Integer.valueOf(1)));
        expectCce("ref CAE wrong expected type", () -> {
            String prev = (String) vhStr.compareAndExchange(o, (Object) Integer.valueOf(1), "c");
            if (prev == "") System.out.print("");
        });
        expectCce("static ref CAS wrong expected type", () -> vhSStr.compareAndSet((Object) Integer.valueOf(1), "x"));

        // 8. Array VarHandle expected-value check and multi-dimensional array component checks.
        String[] sa = new String[] { "x", "y" };
        VarHandle vhOA = MethodHandles.arrayElementVarHandle(Object[].class);
        VarHandle vhSA = MethodHandles.arrayElementVarHandle(String[].class);
        check(!vhOA.compareAndSet((Object[]) sa, 0, (Object) Integer.valueOf(1), "z"),
              "Object[] VH CAS on String[] allows mismatched expected Object");
        expectAse("Object[] VH CAS on String[] rejects wrong new value",
                  () -> vhOA.compareAndSet((Object[]) sa, 0, "nope", (Object) Integer.valueOf(1)));
        expectCce("String[] VH CAS rejects wrong expected type",
                  () -> vhSA.compareAndSet(sa, 0, (Object) Integer.valueOf(1), "z"));

        String[][] s2 = new String[2][];
        VarHandle vhS2 = MethodHandles.arrayElementVarHandle(String[][].class);
        vhS2.set(s2, 0, new String[] { "ok" });
        check("ok".equals(s2[0][0]), "String[][] VH valid set");
        vhS2.set(s2, 0, null);
        check(s2[0] == null, "String[][] VH null set");
        expectCce("String[][] VH rejects String element", () -> vhS2.set(s2, 0, (Object) "bad"));
        expectCce("String[][] VH CAS rejects String expected",
                  () -> vhS2.compareAndSet(s2, 0, (Object) "bad", new String[0]));
        expectAse("Object[] VH rejects String into String[][]",
                  () -> vhOA.set((Object[]) s2, 0, (Object) "bad"));
        expectAse("Object[] VH CAS rejects String into String[][]",
                  () -> vhOA.compareAndSet((Object[]) s2, 0, null, (Object) "bad"));

        int[][] i2 = new int[1][];
        vhOA.set((Object[]) i2, 0, new int[] { 7 });
        check(i2[0][0] == 7, "Object[] VH valid int[] into int[][]");
        expectAse("Object[] VH rejects long[] into int[][]",
                  () -> vhOA.set((Object[]) i2, 0, new long[] { 7L }));

        System.out.println("FR49_VARHANDLE_OK");
    }
}
