import java.io.InputStream;
import java.io.Serializable;
import java.lang.annotation.ElementType;
import java.lang.annotation.Retention;
import java.lang.annotation.RetentionPolicy;
import java.lang.annotation.Target;
import java.util.function.IntBinaryOperator;
import java.util.function.IntUnaryOperator;

public class DexAotFixture {

    enum Mode { ALPHA, BETA, GAMMA }

    @Retention(RetentionPolicy.RUNTIME)
    @Target({ElementType.TYPE, ElementType.FIELD, ElementType.METHOD})
    @interface InnerTag {
        String label() default "default-inner";
        int code() default 7;
    }

    @Retention(RetentionPolicy.RUNTIME)
    @Target({ElementType.TYPE, ElementType.FIELD, ElementType.METHOD})
    @interface RichAnno {
        String name();
        int count() default 42;
        long big() default 1234567890123L;
        float ratio() default 1.5f;
        double scale() default 2.25;
        boolean flag() default true;
        byte bval() default -5;
        short sval() default 1234;
        char cval() default 'Z';
        Mode mode() default Mode.BETA;
        Class<?> cls() default String.class;
        InnerTag inner() default @InnerTag;
        int[] nums() default {10, 20, 30};
    }

    interface SerOp extends IntUnaryOperator, Serializable {}

    // Static constant fields (encoded via DEX static_values_off)
    public static final boolean SF_Z = true;
    public static final byte SF_B = -42;
    public static final short SF_S = 12345;
    public static final char SF_C = 'K';
    public static final int SF_I = 987654;
    public static final long SF_J = 9876543210123L;
    public static final float SF_F = 1.5f;
    public static final double SF_D = 2.5;
    public static final String SF_STR = "dex-static-const";

    @RichAnno(name = "annotated-field", count = 9, mode = Mode.GAMMA,
              inner = @InnerTag(label = "field-inner", code = 99), nums = {3, 4})
    public static int annotatedField = 11;

    @RichAnno(name = "annotated-class")
    static class AnnotatedBox {
        @RichAnno(name = "annotated-method", flag = false)
        public int taggedMethod() {
            return 1;
        }
    }

    // 1. Ambiguous const/4 0 passed simultaneously as int, Object (null), and float
    static String zeroAmbigSink(int i, Object o, float f, long j, double d) {
        return i + ":" + (o == null ? "null" : o.toString()) + ":" +
               Float.floatToRawIntBits(f) + ":" + j + ":" + Double.doubleToRawLongBits(d);
    }

    static float selectFloat(boolean cond) {
        return cond ? 0.0f : 1.0f;
    }

    static double selectDouble(boolean cond) {
        return cond ? 0.0 : 1.0;
    }

    static int selectInt(boolean cond) {
        return cond ? 0 : 1;
    }

    static long selectLong(boolean cond) {
        return cond ? 0L : 1L;
    }

    static String testZeroAmbiguity(boolean t, boolean f) {
        String s1 = zeroAmbigSink(0, null, 0.0f, 0L, 0.0);
        float fv = selectFloat(t) + selectFloat(f) * 3.0f;
        double dv = selectDouble(t) + selectDouble(f) * 5.0;
        int iv = selectInt(t) + selectInt(f) * 7;
        long jv = selectLong(t) + selectLong(f) * 11L;
        Object maybeNull = t ? null : "nonnull";
        int refCmp = (maybeNull == null ? 1 : 0) + (maybeNull != null ? 10 : 0);
        return s1 + "|" + fv + "|" + dv + "|" + iv + "|" + jv + "|" + refCmp;
    }

    // 2. Packed-switch and sparse-switch
    static int packedSwitch(int x) {
        switch (x) {
            case -2: return 10;
            case -1: return 20;
            case 0:  return 30;
            case 1:  return 40;
            case 2:  return 50;
            default: return -99;
        }
    }

    static int sparseSwitch(int x) {
        switch (x) {
            case Integer.MIN_VALUE: return 1;
            case -1000: return 2;
            case 7: return 3;
            case 100000: return 4;
            case Integer.MAX_VALUE: return 5;
            default: return 0;
        }
    }

    // 3. fill-array-data (small unrolled <= 256 AND large > 256 chunked loop)
    static String testFillArrayData() {
        byte[] ba = new byte[]{-128, -1, 0, 1, 42, 127, -55, 99};
        boolean[] za = new boolean[]{true, false, true, true, false, false, true, false};
        short[] sa = new short[]{-32768, -1, 0, 1, 1234, 32767, -456, 789};
        char[] ca = new char[]{'A', 'z', '0', '9', 0x00FF, 0x1234, 0x7FFF, '!'};
        int[] ia = new int[]{Integer.MIN_VALUE, -1, 0, 1, 42, 99999, 0x12345678, Integer.MAX_VALUE};
        float[] fa = new float[]{-0.0f, 0.0f, 1.0f, -2.5f, 3.25f, 123.5f, -0.125f, 99.75f};
        long[] ja = new long[]{Long.MIN_VALUE, -1L, 0L, 1L, 0x1122334455667788L, Long.MAX_VALUE};
        double[] da = new double[]{-0.0, 0.0, 1.0, -3.5, 6.125, 1e10};

        long sum = 0;
        for (byte v : ba) sum = sum * 31 + v;
        for (boolean v : za) sum = sum * 31 + (v ? 1 : 0);
        for (short v : sa) sum = sum * 31 + v;
        for (char v : ca) sum = sum * 31 + v;
        for (int v : ia) sum = sum * 31 + v;
        for (float v : fa) sum = sum * 31 + Float.floatToRawIntBits(v);
        for (long v : ja) sum = sum * 31 + v;
        for (double v : da) sum = sum * 31 + Double.doubleToRawLongBits(v);

        // Large (> 256) fill-array-data tables exercising chunked ASCII loop
        byte[] bigB = new byte[300];
        // Also static constant large array via helper
        int bigSum = checkLargeTables();
        return sum + ":" + bigSum + ":" + bigB.length;
    }

    static int checkLargeTables() {
        byte[] bigBytes = new byte[]{
             0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
            16,17,18,19,20,21,22,23,24,25, 26, 27, 28, 29, 30, 31,
            32,33,34,35,36,37,38,39,40,41, 42, 43, 44, 45, 46, 47,
            48,49,50,51,52,53,54,55,56,57, 58, 59, 60, 61, 62, 63,
            64,65,66,67,68,69,70,71,72,73, 74, 75, 76, 77, 78, 79,
            80,81,82,83,84,85,86,87,88,89, 90, 91, 92, 93, 94, 95,
            96,97,98,99,100,101,102,103,104,105,106,107,108,109,110,111,
            112,113,114,115,116,117,118,119,120,121,122,123,124,125,126,127,
            -128,-127,-126,-125,-124,-123,-122,-121,-120,-119,-118,-117,-116,-115,-114,-113,
            -112,-111,-110,-109,-108,-107,-106,-105,-104,-103,-102,-101,-100,-99,-98,-97,
            -96,-95,-94,-93,-92,-91,-90,-89,-88,-87,-86,-85,-84,-83,-82,-81,
            -80,-79,-78,-77,-76,-75,-74,-73,-72,-71,-70,-69,-68,-67,-66,-65,
            -64,-63,-62,-61,-60,-59,-58,-57,-56,-55,-54,-53,-52,-51,-50,-49,
            -48,-47,-46,-45,-44,-43,-42,-41,-40,-39,-38,-37,-36,-35,-34,-33,
            -32,-31,-30,-29,-28,-27,-26,-25,-24,-23,-22,-21,-20,-19,-18,-17,
            -16,-15,-14,-13,-12,-11,-10,-9,-8,-7,-6,-5,-4,-3,-2,-1,
            10,20,30,40,50,60,70,80,90,100,110,120,-120,-110,-100,-90,
            -80,-70,-60,-50,-40,-30,-20,-10,5,15,25,35,45,55,65,75
        };
        int h = 0;
        for (int i = 0; i < bigBytes.length; i++) h = h * 31 + (bigBytes[i] & 0xFF);

        int[] bigInts = new int[280];
        // Build a 270-element literal int array (triggers >256 fill-array-data for elem_width=4)
        int[] litInts = new int[]{
            1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,
            21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
            41,42,43,44,45,46,47,48,49,50,51,52,53,54,55,56,57,58,59,60,
            61,62,63,64,65,66,67,68,69,70,71,72,73,74,75,76,77,78,79,80,
            81,82,83,84,85,86,87,88,89,90,91,92,93,94,95,96,97,98,99,100,
            101,102,103,104,105,106,107,108,109,110,111,112,113,114,115,116,117,118,119,120,
            121,122,123,124,125,126,127,128,129,130,131,132,133,134,135,136,137,138,139,140,
            141,142,143,144,145,146,147,148,149,150,151,152,153,154,155,156,157,158,159,160,
            161,162,163,164,165,166,167,168,169,170,171,172,173,174,175,176,177,178,179,180,
            181,182,183,184,185,186,187,188,189,190,191,192,193,194,195,196,197,198,199,200,
            201,202,203,204,205,206,207,208,209,210,211,212,213,214,215,216,217,218,219,220,
            221,222,223,224,225,226,227,228,229,230,231,232,233,234,235,236,237,238,239,240,
            241,242,243,244,245,246,247,248,249,250,251,252,253,254,255,256,257,258,259,260,
            -1,-2,-3,-4,-5,Integer.MIN_VALUE,Integer.MAX_VALUE,0,999,-999
        };
        for (int v : litInts) h = h * 31 + v;
        return h + bigInts.length;
    }

    // 4. filled-new-array & filled-new-array/range
    static int testFilledNewArray(int a, int b, int c, int d, int e, int f) {
        int[] small = new int[]{a, b, c};
        int[] six = new int[]{a, b, c, d, e, f};
        int s = 0;
        for (int v : small) s += v;
        for (int v : six) s += v * 2;
        return s;
    }

    // 5. 64-bit long/double ops, shifts, rsub, bitwise not, NaN comparisons
    static String testArithmeticAndWide(int x, long y, float f, double d) {
        int r1 = 100 - x;        // rsub-int/lit8
        int r2 = 10000 - x;      // rsub-int (lit16)
        int r3 = ~x;             // not-int
        long j1 = ~y;            // not-long
        long j2 = (y << 3) ^ (y >> 2) ^ (y >>> 5);
        int fcmp = (f < Float.NaN ? 1 : 0) + (f > Float.NaN ? 2 : 0) + (f == f ? 4 : 0);
        int dcmp = (d < Double.NaN ? 1 : 0) + (d > Double.NaN ? 2 : 0) + (d == d ? 4 : 0);
        return r1 + ":" + r2 + ":" + r3 + ":" + j1 + ":" + j2 + ":" + fcmp + ":" + dcmp;
    }

    // 6. invoke-custom lambdas + altMetafactory + StringConcatFactory
    static String testInvokeCustom(int base) {
        IntUnaryOperator stateless = x -> x * 3 + 1;
        IntUnaryOperator capturing = x -> x + base;
        IntBinaryOperator bin = (a, b) -> a * 10 + b;
        SerOp ser = x -> x - base;
        int res = stateless.applyAsInt(4) + capturing.applyAsInt(5) +
                  bin.applyAsInt(2, 3) + ser.applyAsInt(20);
        return "indy=" + res + ",ser=" + (ser instanceof Serializable) + ",b=" + base;
    }

    // 7. Exceptions, catch-all, synchronized block (returning const inside try), synchronized method
    static final Object LOCK = new Object();
    static int syncCounter = 0;

    static synchronized int syncMethod(int delta) {
        syncCounter += delta;
        return syncCounter;
    }

    static int syncBlockEarlyReturn(boolean early) {
        synchronized (LOCK) {
            if (early) {
                syncCounter += 1;
                return 1;
            }
            syncCounter += 10;
            return 0;
        }
    }

    static String testExceptionsAndSync() {
        StringBuilder sb = new StringBuilder();
        try {
            int z = 0;
            try {
                if (syncBlockEarlyReturn(true) == 1) {
                    z = syncBlockEarlyReturn(false);
                    throw new IllegalStateException("boom:" + z);
                }
            } catch (IllegalArgumentException e) {
                sb.append("bad");
            } finally {
                sb.append("fin:").append(z).append(",");
            }
        } catch (IllegalStateException e) {
            sb.append("caught:").append(e.getMessage()).append(",");
        }
        sb.append("sync:").append(syncMethod(5));
        return sb.toString();
    }

    // 8. Stack-trace line numbers from DEX debug_info_item + SourceFile
    static int throwingHelperLine() {
        try {
            throw new RuntimeException("trace-probe");
        } catch (RuntimeException e) {
            StackTraceElement top = e.getStackTrace()[0];
            String fn = top.getFileName();
            if (!"DexAotFixture.java".equals(fn)) {
                throw new AssertionError("unexpected SourceFile: " + fn);
            }
            return top.getLineNumber();
        }
    }

    // 9. Annotations & static_values reflection
    static String testAnnotationsAndStatics(boolean checkDefaults) throws Exception {
        RichAnno ca = AnnotatedBox.class.getAnnotation(RichAnno.class);
        RichAnno fa = DexAotFixture.class.getField("annotatedField").getAnnotation(RichAnno.class);
        RichAnno ma = AnnotatedBox.class.getMethod("taggedMethod").getAnnotation(RichAnno.class);
        StringBuilder sb = new StringBuilder();
        sb.append(ca.name());
        if (checkDefaults) {
            sb.append("/").append(ca.count()).append("/").append(ca.big())
              .append("/").append(ca.ratio()).append("/").append(ca.scale())
              .append("/").append(ca.flag()).append("/").append(ca.bval())
              .append("/").append(ca.sval()).append("/").append(ca.cval())
              .append("/").append(ca.mode()).append("/").append(ca.inner().label())
              .append("/").append(ca.inner().code()).append("/").append(ca.nums().length);
        }
        sb.append("|").append(fa.name()).append("/").append(fa.count())
          .append("/").append(fa.mode()).append("/").append(fa.inner().label())
          .append("/").append(fa.inner().code()).append("/").append(fa.nums().length)
          .append("|").append(ma.name()).append("/").append(ma.flag())
          .append("|").append(SF_Z).append(":").append(SF_B).append(":").append(SF_S)
          .append(":").append(SF_C).append(":").append(SF_I).append(":").append(SF_J)
          .append(":").append(SF_F).append(":").append(SF_D).append(":").append(SF_STR);
        return sb.toString();
    }

    // 10. Optional resource probe (used in APK embedding vs --no-resources check)
    static String probeApkResource() throws Exception {
        InputStream in = DexAotFixture.class.getClassLoader().getResourceAsStream("assets/hello.txt");
        if (in == null) return "NO_RES";
        byte[] buf = new byte[64];
        int n = in.read(buf);
        in.close();
        return new String(buf, 0, n, "UTF-8").trim();
    }

    public static void main(String[] args) throws Exception {
        System.out.println("ZERO=" + testZeroAmbiguity(true, false));
        System.out.println("PSW=" + packedSwitch(-2) + "," + packedSwitch(0) + "," + packedSwitch(2) + "," + packedSwitch(9));
        System.out.println("SSW=" + sparseSwitch(Integer.MIN_VALUE) + "," + sparseSwitch(7) + "," + sparseSwitch(Integer.MAX_VALUE) + "," + sparseSwitch(42));
        System.out.println("FAD=" + testFillArrayData());
        System.out.println("FNA=" + testFilledNewArray(1, 2, 3, 4, 5, 6));
        System.out.println("ARITH=" + testArithmeticAndWide(17, 0x0123456789ABCDEFL, 1.25f, 2.75));
        System.out.println("INDY=" + testInvokeCustom(7));
        System.out.println("EXC=" + testExceptionsAndSync());
        boolean skipLine = false;
        boolean checkDefaults = true;
        boolean checkRes = false;
        for (String a : args) {
            if ("no-line".equals(a)) skipLine = true;
            if ("no-defaults".equals(a)) checkDefaults = false;
            if ("check-res".equals(a)) checkRes = true;
        }
        if (!skipLine) {
            System.out.println("LINE=" + throwingHelperLine());
        }
        System.out.println("ANNO=" + testAnnotationsAndStatics(checkDefaults));
        if (checkRes) {
            System.out.println("RES=" + probeApkResource());
        }
    }
}
