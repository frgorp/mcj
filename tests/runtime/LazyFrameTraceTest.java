public class LazyFrameTraceTest {
    static class Box {
        int value;
        byte[] data;

        Box(int v, byte[] d) {
            this.value = v;
            this.data = d;
        }
    }

    static class CopyBox {
        int value;

        CopyBox(Box other) {
            this.value = other.value;
        }
    }

    interface Tag {
        int id(int base);
    }

    static class TagA extends Box implements Tag {
        TagA(int v) {
            super(v, null);
        }

        public int id(int base) {
            return base + this.value;
        }
    }

    static class TagB extends Box implements Tag {
        TagB(int v) {
            super(v, null);
        }

        public int id(int base) {
            return base - this.value;
        }
    }

    interface Marker {
    }

    static class Marked implements Marker {
    }

    static class Unmarked {
    }

    interface Fn {
        int apply(int x);
    }

    static volatile int sinkI;
    static volatile long sinkJ;
    static volatile float sinkF;
    static volatile double sinkD;
    static volatile Object sinkO;
    static volatile boolean gcStop;

    private static int nothrowAdd(int a, int b) {
        return a + b + 1;
    }

    // Lazy-frame helpers below intentionally avoid try/catch and allocations.
    static int lazyGetField(Box b) {
        return b.value;
    }

    static void lazyPutField(Box b, int v) {
        b.value = v;
    }

    static int lazyArrLen(int[] a) {
        return a.length;
    }

    static int lazyIaload(int[] a, int i) {
        return a[i];
    }

    static long lazyLaload(long[] a, int i) {
        return a[i];
    }

    static float lazyFaload(float[] a, int i) {
        return a[i];
    }

    static double lazyDaload(double[] a, int i) {
        return a[i];
    }

    static Object lazyAaload(Object[] a, int i) {
        return a[i];
    }

    static int lazyBaloadByte(byte[] a, int i) {
        return a[i];
    }

    static boolean lazyBaloadBool(boolean[] a, int i) {
        return a[i];
    }

    static int lazyCaload(char[] a, int i) {
        return a[i];
    }

    static int lazySaload(short[] a, int i) {
        return a[i];
    }

    static void lazyIastore(int[] a, int i, int v) {
        a[i] = v;
    }

    static void lazyLastore(long[] a, int i, long v) {
        a[i] = v;
    }

    static void lazyFastore(float[] a, int i, float v) {
        a[i] = v;
    }

    static void lazyDastore(double[] a, int i, double v) {
        a[i] = v;
    }

    static void lazyAastore(Object[] a, int i, Object v) {
        a[i] = v;
    }

    static void lazyBastoreByte(byte[] a, int i, byte v) {
        a[i] = v;
    }

    static void lazyBastoreBool(boolean[] a, int i, boolean v) {
        a[i] = v;
    }

    static void lazyCastore(char[] a, int i, char v) {
        a[i] = v;
    }

    static void lazySastore(short[] a, int i, short v) {
        a[i] = v;
    }

    static int lazyIdiv(int a, int b) {
        return a / b;
    }

    static int lazyIrem(int a, int b) {
        return a % b;
    }

    static long lazyLdiv(long a, long b) {
        return a / b;
    }

    static long lazyLrem(long a, long b) {
        return a % b;
    }

    static Box lazyCastBox(Object o) {
        return (Box) o;
    }

    static Marker lazyCastMarker(Object o) {
        return (Marker) o;
    }

    static String lazyCastString(Object o) {
        return (String) o;
    }

    static CharSequence lazyCastCharSeq(Object o) {
        return (CharSequence) o;
    }

    static byte[] lazyCastByteArr(Object o) {
        return (byte[]) o;
    }

    static Fn lazyCastFn(Object o) {
        return (Fn) o;
    }

    static int lazyInstanceofMix(Object o) {
        int m = 0;
        if (o instanceof Box) m |= 1;
        if (o instanceof Marker) m |= 2;
        if (o instanceof String) m |= 4;
        if (o instanceof byte[]) m |= 8;
        return m;
    }

    static int lazyBimorphicCall(Tag t, int base) {
        return nothrowAdd(t.id(base), 2);
    }

    static int lazyCompareBytes(Box a, Box b) {
        byte[] da = a.data;
        byte[] db = b.data;
        int n = Math.min(da.length, db.length);
        for (int i = 0; i < n; i++) {
            int d = (da[i] & 0xff) - (db[i] & 0xff);
            if (d != 0) return d;
        }
        return da.length - db.length;
    }

    // Multiple distinct throwing lines inside one lazy-frame method.
    static int lazyMultiSite(int mode, Box b, int[] ia, Object[] oa, Object val, Object csObj, int idx, int div) {
        if (mode == 0) {
            return b.value;
        }
        if (mode == 1) {
            return ia[idx];
        }
        if (mode == 2) {
            return idx / div;
        }
        if (mode == 3) {
            oa[idx] = val;
            return 1;
        }
        if (mode == 4) {
            Box c = (Box) val;
            return c == null ? 0 : c.value;
        }
        if (mode == 5) {
            // Slow-path covariant aastore + slow-path checkcast succeed, then NPE throws on next line.
            oa[0] = val;
            CharSequence cs = (CharSequence) csObj;
            int extra = cs == null ? 0 : 1;
            return b.value + extra;
        }
        return -1;
    }

    static long lazyScanMediumInt(int[] a) {
        long sum = 0;
        for (int i = 0; i < a.length; i++) {
            sum += a[i];
        }
        return sum;
    }

    static long lazyFillAndScanMediumByte(byte[] a) {
        long sum = 0;
        for (int i = 0; i < a.length; i++) {
            a[i] = (byte) (i * 31 + 7);
        }
        for (int i = 0; i < a.length; i++) {
            sum += a[i];
        }
        return sum;
    }

    static int lazyScanMediumObj(Object[] a) {
        int acc = 0;
        for (int i = 0; i < a.length; i++) {
            Box b = (Box) a[i];
            if (b != null) acc += b.value;
        }
        return acc;
    }

    static void check(boolean cond, String msg) {
        if (!cond) {
            throw new RuntimeException("FAIL: " + msg);
        }
    }

    static int captureLine(Throwable t, String expectedClass, String expectedMethod) {
        StackTraceElement[] st = t.getStackTrace();
        check(st.length >= 2, expectedMethod + ": stack trace too short");
        StackTraceElement top = st[0];
        check(expectedClass.equals(top.getClassName()),
              expectedMethod + ": class=" + top.getClassName() + " want=" + expectedClass);
        check(expectedMethod.equals(top.getMethodName()),
              expectedMethod + ": method=" + top.getMethodName() + " want=" + expectedMethod);
        check("LazyFrameTraceTest.java".equals(top.getFileName()),
              expectedMethod + ": file=" + top.getFileName());
        check(top.getLineNumber() > 0, expectedMethod + ": line=" + top.getLineNumber());
        return top.getLineNumber();
    }

    static int recurseAndThrow(int depth, int[] a) {
        if (depth == 0) {
            return lazyIaload(a, 99);
        }
        return recurseAndThrow(depth - 1, a) + 1;
    }

    static int[] makeMediumInt(int n) {
        int[] a = new int[n];
        for (int i = 0; i < n; i++) a[i] = i + 1;
        return a;
    }

    static Object[] makeMediumObj(int n) {
        Object[] a = new Object[n];
        for (int i = 0; i < n; i++) a[i] = new Box(i & 15, null);
        return a;
    }

    public static void main(String[] args) throws Exception {
        int mainDepth = new Throwable().getStackTrace().length;
        Box box = new Box(42, new byte[]{1, 2, -1});
        Box box2 = new Box(7, new byte[]{1, 2, 0});
        TagA tagA = new TagA(10);
        TagB tagB = new TagB(4);
        int[] ia = new int[]{11, 22, 33};
        long[] ja = new long[]{100L, -200L};
        float[] fa = new float[]{1.5f, -2.5f};
        double[] da = new double[]{3.25, -4.5};
        byte[] ba = new byte[]{-128, -1, 0, 1, 127};
        boolean[] za = new boolean[]{true, false, true};
        char[] ca = new char[]{'A', '\uFFFF'};
        short[] sa = new short[]{-32768, 32767};
        String[] stra = new String[]{"hi", "there"};
        Box[] boxa = new Box[2];
        Object[] obja = new Object[2];

        // Basic non-throwing semantics.
        check(lazyGetField(box) == 42, "getfield");
        lazyPutField(box, 43);
        check(box.value == 43, "putfield");
        check(lazyArrLen(ia) == 3, "arrlen");
        check(lazyIaload(ia, 1) == 22, "iaload");
        check(lazyLaload(ja, 1) == -200L, "laload");
        check(lazyFaload(fa, 1) == -2.5f, "faload");
        check(lazyDaload(da, 1) == -4.5, "daload");
        check("there".equals(lazyAaload(stra, 1)), "aaload");
        check(lazyBaloadByte(ba, 0) == -128 && lazyBaloadByte(ba, 1) == -1 && lazyBaloadByte(ba, 4) == 127, "baload byte");
        check(lazyBaloadBool(za, 0) && !lazyBaloadBool(za, 1) && lazyBaloadBool(za, 2), "baload bool");
        check(lazyCaload(ca, 1) == 65535, "caload");
        check(lazySaload(sa, 0) == -32768, "saload");

        lazyIastore(ia, 2, 99);
        check(ia[2] == 99, "iastore");
        lazyLastore(ja, 0, 777L);
        check(ja[0] == 777L, "lastore");
        lazyFastore(fa, 0, 9.5f);
        check(fa[0] == 9.5f, "fastore");
        lazyDastore(da, 0, 12.75);
        check(da[0] == 12.75, "dastore");
        lazyBastoreByte(ba, 2, (byte) -55);
        check(ba[2] == -55, "bastore byte");
        lazyBastoreBool(za, 1, true);
        lazyBastoreBool(za, 0, false);
        check(!za[0] && za[1] && za[2], "bastore bool");
        lazyCastore(ca, 0, (char) 0x12345);
        check(ca[0] == 0x2345, "castore");
        lazySastore(sa, 1, (short) -12);
        check(sa[1] == -12, "sastore");

        // aastore fast paths (null, Object[], exact) and slow path (covariant).
        lazyAastore(obja, 0, "abc");
        lazyAastore(obja, 1, tagA);
        lazyAastore(stra, 0, "ok");
        lazyAastore(stra, 1, null);
        lazyAastore(boxa, 0, box);
        lazyAastore(boxa, 1, tagA); // covariant slow path
        check(boxa[1] == tagA && stra[0].equals("ok") && stra[1] == null, "aastore ok");

        // div/rem including MIN_VALUE / -1 and MIN_VALUE % -1.
        check(lazyIdiv(Integer.MIN_VALUE, -1) == Integer.MIN_VALUE, "idiv min");
        check(lazyIrem(Integer.MIN_VALUE, -1) == 0, "irem min");
        check(lazyIdiv(-17, 5) == -3 && lazyIrem(-17, 5) == -2, "idiv/irem");
        check(lazyLdiv(Long.MIN_VALUE, -1L) == Long.MIN_VALUE, "ldiv min");
        check(lazyLrem(Long.MIN_VALUE, -1L) == 0L, "lrem min");
        check(lazyLdiv(-17L, 5L) == -3L && lazyLrem(-17L, 5L) == -2L, "ldiv/lrem");

        // checkcast & instanceof fast/slow paths.
        Marked mk = new Marked();
        check(lazyCastBox(null) == null && lazyCastBox(tagA) == tagA, "cast box");
        check(lazyCastMarker(null) == null && lazyCastMarker(mk) == mk, "cast marker");
        check(lazyCastString(null) == null && "x".equals(lazyCastString("x")), "cast string");
        check(lazyCastCharSeq(null) == null && "x".equals(lazyCastCharSeq("x").toString()), "cast charseq");
        check(lazyCastByteArr(null) == null && lazyCastByteArr(ba) == ba, "cast byte[]");
        Fn fn = x -> x + 1;
        check(lazyCastFn(null) == null && lazyCastFn(fn) == fn && lazyCastFn(fn).apply(9) == 10, "cast lambda");
        check(lazyInstanceofMix(null) == 0, "iof null");
        check(lazyInstanceofMix(tagA) == 1, "iof box");
        check(lazyInstanceofMix(mk) == 2, "iof marker");
        check(lazyInstanceofMix("s") == 4, "iof string");
        check(lazyInstanceofMix(ba) == 8, "iof byte[]");

        // Bimorphic nothrow call + byte array compare.
        check(lazyBimorphicCall(tagA, 5) == 18, "bimorph A");
        check(lazyBimorphicCall(tagB, 5) == 4, "bimorph B");
        check(lazyCompareBytes(box, box2) == 255, "compareBytes");
        check(lazyCompareBytes(box2, box) == -255, "compareBytes rev");
        check(lazyCompareBytes(box, box) == 0, "compareBytes eq");

        // Constructor with lazy frame (Object.<init> + getfield on arg).
        CopyBox cb = new CopyBox(box);
        check(cb.value == 43, "CopyBox ok");
        try {
            sinkO = new CopyBox(null);
            check(false, "CopyBox null");
        } catch (NullPointerException e) {
            captureLine(e, "LazyFrameTraceTest$CopyBox", "<init>");
        }

        // Verify top-frame stack traces for all exception kinds.
        String cls = "LazyFrameTraceTest";
        try { sinkI = lazyGetField(null); check(false, "npe getfield"); }
        catch (NullPointerException e) { captureLine(e, cls, "lazyGetField"); }
        try { lazyPutField(null, 1); check(false, "npe putfield"); }
        catch (NullPointerException e) { captureLine(e, cls, "lazyPutField"); }
        try { sinkI = lazyArrLen(null); check(false, "npe arrlen"); }
        catch (NullPointerException e) { captureLine(e, cls, "lazyArrLen"); }
        try { sinkI = lazyIaload(null, 0); check(false, "npe iaload"); }
        catch (NullPointerException e) { captureLine(e, cls, "lazyIaload"); }
        try { sinkJ = lazyLaload(null, 0); check(false, "npe laload"); }
        catch (NullPointerException e) { captureLine(e, cls, "lazyLaload"); }
        try { sinkF = lazyFaload(null, 0); check(false, "npe faload"); }
        catch (NullPointerException e) { captureLine(e, cls, "lazyFaload"); }
        try { sinkD = lazyDaload(null, 0); check(false, "npe daload"); }
        catch (NullPointerException e) { captureLine(e, cls, "lazyDaload"); }
        try { sinkO = lazyAaload(null, 0); check(false, "npe aaload"); }
        catch (NullPointerException e) { captureLine(e, cls, "lazyAaload"); }
        try { sinkI = lazyBaloadByte(null, 0); check(false, "npe baload"); }
        catch (NullPointerException e) { captureLine(e, cls, "lazyBaloadByte"); }
        try { sinkI = lazyBaloadBool(null, 0) ? 1 : 0; check(false, "npe bool"); }
        catch (NullPointerException e) { captureLine(e, cls, "lazyBaloadBool"); }
        try { sinkI = lazyCaload(null, 0); check(false, "npe caload"); }
        catch (NullPointerException e) { captureLine(e, cls, "lazyCaload"); }
        try { sinkI = lazySaload(null, 0); check(false, "npe saload"); }
        catch (NullPointerException e) { captureLine(e, cls, "lazySaload"); }
        try { lazyIastore(null, 0, 1); check(false, "npe iastore"); }
        catch (NullPointerException e) { captureLine(e, cls, "lazyIastore"); }
        try { lazyAastore(null, 99, Integer.valueOf(1)); check(false, "npe aastore order"); }
        catch (NullPointerException e) { captureLine(e, cls, "lazyAastore"); }
        try { sinkI = lazyBimorphicCall(null, 1); check(false, "npe bimorph"); }
        catch (NullPointerException e) { captureLine(e, cls, "lazyBimorphicCall"); }

        try { sinkI = lazyIaload(ia, -1); check(false, "oob neg"); }
        catch (ArrayIndexOutOfBoundsException e) { captureLine(e, cls, "lazyIaload"); }
        try { sinkI = lazyIaload(ia, ia.length); check(false, "oob len"); }
        catch (ArrayIndexOutOfBoundsException e) { captureLine(e, cls, "lazyIaload"); }
        try { sinkI = lazyIaload(ia, Integer.MIN_VALUE); check(false, "oob min"); }
        catch (ArrayIndexOutOfBoundsException e) { captureLine(e, cls, "lazyIaload"); }
        try { sinkI = lazyIaload(new int[0], 0); check(false, "oob empty"); }
        catch (ArrayIndexOutOfBoundsException e) { captureLine(e, cls, "lazyIaload"); }
        try { lazyBastoreByte(ba, 5, (byte) 1); check(false, "oob bastore"); }
        catch (ArrayIndexOutOfBoundsException e) { captureLine(e, cls, "lazyBastoreByte"); }
        // JVMS aastore ordering: OOB beats ArrayStoreException.
        try { lazyAastore(stra, 99, Integer.valueOf(1)); check(false, "oob beats ase"); }
        catch (ArrayIndexOutOfBoundsException e) { captureLine(e, cls, "lazyAastore"); }

        try { sinkI = lazyIdiv(10, 0); check(false, "idiv 0"); }
        catch (ArithmeticException e) { captureLine(e, cls, "lazyIdiv"); }
        try { sinkI = lazyIrem(10, 0); check(false, "irem 0"); }
        catch (ArithmeticException e) { captureLine(e, cls, "lazyIrem"); }
        try { sinkJ = lazyLdiv(10L, 0L); check(false, "ldiv 0"); }
        catch (ArithmeticException e) { captureLine(e, cls, "lazyLdiv"); }
        try { sinkJ = lazyLrem(10L, 0L); check(false, "lrem 0"); }
        catch (ArithmeticException e) { captureLine(e, cls, "lazyLrem"); }

        Unmarked um = new Unmarked();
        try { sinkO = lazyCastBox(um); check(false, "cce box"); }
        catch (ClassCastException e) { captureLine(e, cls, "lazyCastBox"); }
        try { sinkO = lazyCastMarker(um); check(false, "cce marker"); }
        catch (ClassCastException e) { captureLine(e, cls, "lazyCastMarker"); }
        try { sinkO = lazyCastString(um); check(false, "cce string"); }
        catch (ClassCastException e) { captureLine(e, cls, "lazyCastString"); }
        try { sinkO = lazyCastCharSeq(um); check(false, "cce charseq"); }
        catch (ClassCastException e) { captureLine(e, cls, "lazyCastCharSeq"); }
        try { sinkO = lazyCastByteArr(ia); check(false, "cce byte[]"); }
        catch (ClassCastException e) { captureLine(e, cls, "lazyCastByteArr"); }
        try { sinkO = lazyCastFn(um); check(false, "cce fn"); }
        catch (ClassCastException e) { captureLine(e, cls, "lazyCastFn"); }

        try { lazyAastore(stra, 0, Integer.valueOf(1)); check(false, "ase str"); }
        catch (ArrayStoreException e) { captureLine(e, cls, "lazyAastore"); }
        TagA[] taa = new TagA[1];
        try { lazyAastore(taa, 0, tagB); check(false, "ase sub"); }
        catch (ArrayStoreException e) { captureLine(e, cls, "lazyAastore"); }

        // Distinct line numbers across all throwing sites in one lazy-frame method.
        int[] lines = new int[6];
        try { lazyMultiSite(0, null, ia, obja, null, null, 0, 1); check(false, "m0"); }
        catch (NullPointerException e) { lines[0] = captureLine(e, cls, "lazyMultiSite"); }
        try { lazyMultiSite(1, box, ia, obja, null, null, 5, 1); check(false, "m1"); }
        catch (ArrayIndexOutOfBoundsException e) { lines[1] = captureLine(e, cls, "lazyMultiSite"); }
        try { lazyMultiSite(2, box, ia, obja, null, null, 5, 0); check(false, "m2"); }
        catch (ArithmeticException e) { lines[2] = captureLine(e, cls, "lazyMultiSite"); }
        try { lazyMultiSite(3, box, ia, stra, um, null, 0, 1); check(false, "m3"); }
        catch (ArrayStoreException e) { lines[3] = captureLine(e, cls, "lazyMultiSite"); }
        try { lazyMultiSite(4, box, ia, obja, um, null, 0, 1); check(false, "m4"); }
        catch (ClassCastException e) { lines[4] = captureLine(e, cls, "lazyMultiSite"); }
        Box[] cov = new Box[1];
        try { lazyMultiSite(5, null, ia, cov, tagA, "hello", 0, 1); check(false, "m5"); }
        catch (NullPointerException e) { lines[5] = captureLine(e, cls, "lazyMultiSite"); }
        for (int i = 1; i < lines.length; i++) {
            check(lines[i] > lines[i - 1], "monotonic lines at " + i + ": " + lines[i - 1] + " vs " + lines[i]);
        }

        // Verify caller frame chain through recursion (50 frames + lazy leaf).
        try {
            recurseAndThrow(50, ia);
            check(false, "recurse");
        } catch (ArrayIndexOutOfBoundsException e) {
            StackTraceElement[] st = e.getStackTrace();
            check(st.length == mainDepth + 52, "recurse depth=" + st.length + " want=" + (mainDepth + 52));
            check("lazyIaload".equals(st[0].getMethodName()), "recurse top");
            for (int i = 1; i <= 51; i++) {
                check("recurseAndThrow".equals(st[i].getMethodName()), "recurse caller " + i);
            }
            check("main".equals(st[52].getMethodName()), "recurse main");
        }

        // 50,000 caught throws + 10,000 normal-returning slow paths (no frame leak).
        int caught = 0;
        for (int i = 0; i < 10000; i++) {
            try { sinkI = lazyGetField(null); } catch (NullPointerException e) { caught++; }
            try { sinkI = lazyIaload(ia, 7); } catch (ArrayIndexOutOfBoundsException e) { caught++; }
            try { sinkI = lazyIdiv(i, 0); } catch (ArithmeticException e) { caught++; }
            try { sinkO = lazyCastString(um); } catch (ClassCastException e) { caught++; }
            try { lazyAastore(stra, 0, um); } catch (ArrayStoreException e) { caught++; }
            lazyAastore(boxa, 0, tagA);
            sinkO = lazyCastCharSeq("ok");
        }
        check(caught == 50000, "caught=" + caught);
        try {
            sinkI = lazyGetField(null);
            check(false, "post-loop npe");
        } catch (NullPointerException e) {
            StackTraceElement[] st = e.getStackTrace();
            check(st.length == mainDepth + 1, "post-loop trace length=" + st.length + " want=" + (mainDepth + 1));
            check("lazyGetField".equals(st[0].getMethodName()), "post-loop top");
            check("main".equals(st[1].getMethodName()), "post-loop caller");
        }

        // Medium heap-backed arrays (8129..65536 B tier) under concurrent GC.
        gcStop = false;
        Thread gcThread = new Thread(new Runnable() {
            public void run() {
                while (!gcStop) {
                    byte[] junk = new byte[16384];
                    sinkO = junk;
                    System.gc();
                }
            }
        });
        gcThread.start();
        try {
            long expectedInt = 4096L * 4097L / 2L;
            long expectedByte = 0;
            for (int i = 0; i < 16384; i++) expectedByte += (byte) (i * 31 + 7);
            int expectedObj = (2048 / 16) * (15 * 16 / 2);
            for (int r = 0; r < 64; r++) {
                check(lazyScanMediumInt(makeMediumInt(4096)) == expectedInt, "med int " + r);
                check(lazyFillAndScanMediumByte(new byte[16384]) == expectedByte, "med byte " + r);
                check(lazyScanMediumObj(makeMediumObj(2048)) == expectedObj, "med obj " + r);
            }
        } finally {
            gcStop = true;
            gcThread.join();
        }

        System.out.println("LAZY_FRAME_TRACE_OK");
    }
}
