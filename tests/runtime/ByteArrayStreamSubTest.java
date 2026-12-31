import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

// Regression tests for MCJ_BK_BYTEARRAY_INPUT_STREAM / MCJ_BK_BYTEARRAY_OUTPUT_STREAM:
// subclass layout, protected buf/pos/mark/count fields, virtual hook dispatch + super calls,
// BAOS GC-managed backing array identity/growth, and STW GC tracing.
public final class ByteArrayStreamSubTest {
    private static volatile Object sink;

    private static void check(boolean cond, String msg) {
        if (!cond) {
            throw new AssertionError("FAIL: " + msg);
        }
    }

    private static class IndexedBAIS extends ByteArrayInputStream {
        long tag;
        int seq;
        String label;
        int[] extra;

        IndexedBAIS(byte[] data, long tag, int seq, String label) {
            super(data);
            this.tag = tag;
            this.seq = seq;
            this.label = label;
            this.extra = new int[]{seq, seq * 3, seq * 7};
        }

        IndexedBAIS(byte[] data, int off, int len, long tag) {
            super(data, off, len);
            this.tag = tag;
            this.seq = off;
            this.label = "slice-" + off + "-" + len;
            this.extra = new int[]{off, len};
        }

        byte[] rawBuf() { return this.buf; }
        int getPos() { return this.pos; }
        int getMark() { return this.mark; }
        int getCount() { return this.count; }
        void setPos(int p) { this.pos = p; }
        void setMark(int m) { this.mark = m; }
        void setCount(int c) { this.count = c; }
        void setBuf(byte[] b) { this.buf = b; }
    }

    private static final class DeepBAIS extends IndexedBAIS {
        long extraTag;
        String note;

        DeepBAIS(byte[] data, long tag, long extraTag, String note) {
            super(data, tag, 99, "deep-parent");
            this.extraTag = extraTag;
            this.note = note;
        }
    }

    private static final class CountingBAIS extends ByteArrayInputStream {
        int singleReads;
        int bulkReads;
        int skips;
        int avails;
        int marks;
        int resets;
        int closes;

        CountingBAIS(byte[] data) {
            super(data);
        }

        @Override
        public int read() {
            singleReads++;
            return super.read();
        }

        @Override
        public int read(byte[] b, int off, int len) {
            bulkReads++;
            return super.read(b, off, len);
        }

        @Override
        public long skip(long n) {
            skips++;
            return super.skip(n);
        }

        @Override
        public int available() {
            avails++;
            return super.available();
        }

        @Override
        public void mark(int readAheadLimit) {
            marks++;
            super.mark(readAheadLimit);
        }

        @Override
        public void reset() {
            resets++;
            super.reset();
        }

        @Override
        public void close() throws IOException {
            closes++;
            super.close();
        }
    }

    private static class ExposedBAOS extends ByteArrayOutputStream {
        long tag;
        int seq;
        String label;
        int[] extra;

        ExposedBAOS(long tag, int seq, String label) {
            super();
            this.tag = tag;
            this.seq = seq;
            this.label = label;
            this.extra = new int[]{seq + 1, seq + 2};
        }

        ExposedBAOS(int initialCap, long tag, String label) {
            super(initialCap);
            this.tag = tag;
            this.seq = initialCap;
            this.label = label;
            this.extra = new int[]{initialCap};
        }

        byte[] rawBuf() { return this.buf; }
        int rawCount() { return this.count; }
        void setRawBuf(byte[] b) { this.buf = b; }
        void setRawCount(int c) { this.count = c; }
    }

    private static final class CountingBAOS extends ByteArrayOutputStream {
        int singleWrites;
        int bulkWrites;
        int flushes;
        int closes;
        int toStrings;

        CountingBAOS() {
            super(4);
        }

        @Override
        public void write(int b) {
            singleWrites++;
            super.write(b);
        }

        @Override
        public void write(byte[] b, int off, int len) {
            bulkWrites++;
            super.write(b, off, len);
        }

        @Override
        public void flush() throws IOException {
            flushes++;
            super.flush();
        }

        @Override
        public void close() throws IOException {
            closes++;
            super.close();
        }

        @Override
        public String toString() {
            toStrings++;
            return "wrapped:" + super.toString();
        }
    }

    private static final class CloneableBAIS extends IndexedBAIS implements Cloneable {
        CloneableBAIS(byte[] data, long tag, String label) {
            super(data, tag, 55, label);
        }

        CloneableBAIS copy() throws CloneNotSupportedException {
            return (CloneableBAIS) super.clone();
        }
    }

    private static final class CloneableBAOS extends ExposedBAOS implements Cloneable {
        CloneableBAOS(long tag, String label) {
            super(8, tag, label);
        }

        CloneableBAOS copy() throws CloneNotSupportedException {
            return (CloneableBAOS) super.clone();
        }
    }

    private static void allocGarbage(int count, int size) {
        for (int i = 0; i < count; i++) {
            byte[] g = new byte[size];
            g[0] = (byte) i;
            sink = g;
        }
        sink = null;
    }

    private static IndexedBAIS makeIsolatedBAIS(int seed) {
        byte[] data = new byte[256];
        for (int i = 0; i < data.length; i++) {
            data[i] = (byte) (seed + i * 13);
        }
        IndexedBAIS is = new IndexedBAIS(data, 0x1122334455667700L | seed, seed, new String("iso-is-" + seed));
        is.skip(10);
        is.mark(0);
        is.skip(5);
        return is;
    }

    private static ExposedBAOS makeIsolatedBAOS(int seed) {
        ExposedBAOS os = new ExposedBAOS(8, 0x5566778899AABB00L | seed, new String("iso-os-" + seed));
        for (int i = 0; i < 200; i++) {
            os.write((seed + i * 7) & 0xFF);
        }
        return os;
    }

    private static void testBAIS() throws Exception {
        // Turbine ByteReader pattern: DataInputStream over ByteArrayInputStream subclass reading pos.
        byte[] raw = new byte[]{
            (byte) 0xCA, (byte) 0xFE, (byte) 0xBA, (byte) 0xBE,
            0x00, 0x00, 0x00, 0x41,
            0x12, 0x34, 0x56, 0x78
        };
        IndexedBAIS bais = new IndexedBAIS(raw, 0xDEADBEEF12345678L, 7, "turbine-mod");
        check(bais.rawBuf() == raw, "rawBuf identity mismatch");
        check(bais.getPos() == 0 && bais.getMark() == 0 && bais.getCount() == 12, "initial pos/mark/count");
        check(bais.markSupported(), "markSupported must be true");

        DataInputStream dis = new DataInputStream(bais);
        int magic = dis.readInt();
        check(magic == 0xCAFEBABE, "magic mismatch: " + Integer.toHexString(magic));
        check(bais.getPos() == 4, "pos after readInt != 4: " + bais.getPos());
        check(bais.available() == 8, "available != 8");

        bais.mark(100);
        check(bais.getMark() == 4, "mark != 4");
        check(dis.readInt() == 65, "major version mismatch");
        check(bais.getPos() == 8, "pos != 8");

        bais.reset();
        check(bais.getPos() == 4, "pos after reset != 4");
        bais.setPos(8);
        check(dis.readInt() == 0x12345678, "seek via pos mismatch");
        check(bais.getPos() == 12 && bais.read() == -1, "EOF mismatch");

        // Mutate buf, mark, count directly.
        byte[] alt = new byte[]{10, 20, 30, 40, 50};
        bais.setBuf(alt);
        bais.setMark(2);
        bais.setCount(4);
        bais.reset();
        check(bais.getPos() == 2 && bais.available() == 2, "mutated buf/mark/count mismatch");
        check(bais.read() == 30 && bais.read() == 40 && bais.read() == -1, "mutated read mismatch");

        // Slice constructor (exact & clamped to buf.length).
        IndexedBAIS exactSlice = new IndexedBAIS(alt, 1, 2, 41L);
        check(exactSlice.getPos() == 1 && exactSlice.getMark() == 1 && exactSlice.getCount() == 3, "exact slice mismatch");
        check(exactSlice.read() == 20 && exactSlice.read() == 30 && exactSlice.read() == -1, "exact slice reads");
        IndexedBAIS sliced = new IndexedBAIS(alt, 1, 100, 42L);
        check(sliced.getPos() == 1 && sliced.getMark() == 1 && sliced.getCount() == 5, "clamped slice mismatch");
        check(sliced.read() == 20, "slice first byte mismatch");

        // Bounds edge cases when subclass sets pos at/outside [0, count].
        bais.setPos(bais.getCount());
        check(bais.available() == 0 && bais.skip(5) == 0 && bais.read() == -1, "pos == count edge case");
        bais.setPos(99);
        check(bais.read() == -1, "pos > count read should return -1");
        bais.setPos(-1);
        bais.setCount(2);
        boolean threw = false;
        try {
            bais.read();
        } catch (ArrayIndexOutOfBoundsException expected) {
            threw = true;
        }
        check(threw, "negative pos read should throw AIOOBE");
        bais.setPos(0);

        // Self-overlapping read into own buf.
        byte[] ov = new byte[]{1, 2, 3, 4, 5, 6};
        IndexedBAIS ovIs = new IndexedBAIS(ov, 1L, 0, "ov");
        check(ovIs.read(ov, 2, 3) == 3, "overlap read count");
        check(Arrays.equals(ov, new byte[]{1, 2, 1, 2, 3, 6}), "overlap read bytes");

        // Verify user fields untouched.
        check(bais.tag == 0xDEADBEEF12345678L && bais.seq == 7 && "turbine-mod".equals(bais.label), "bais user fields corrupted");
        check(bais.extra.length == 3 && bais.extra[2] == 49, "bais extra corrupted");

        // 2-level subclass.
        DeepBAIS deep = new DeepBAIS(alt, 0x1111L, 0x2222L, "leaf");
        check(deep.read() == 10 && deep.getPos() == 1 && deep.tag == 0x1111L
                && deep.extraTag == 0x2222L && "leaf".equals(deep.note), "deep subclass mismatch");

        // Batch of 128 adjacent instances (OOB guard).
        List<IndexedBAIS> batch = new ArrayList<>();
        for (int i = 0; i < 128; i++) {
            byte[] d = new byte[]{(byte) i, (byte) (i + 1), (byte) (i + 2)};
            IndexedBAIS item = new IndexedBAIS(d, 0xABCD0000L + i, i, new String("bi-" + i));
            check(item.read() == (i & 0xFF), "batch read mismatch at " + i);
            batch.add(item);
        }
        for (int i = 0; i < 128; i++) {
            IndexedBAIS item = batch.get(i);
            check(item.getPos() == 1 && item.getCount() == 3, "batch pos/count mismatch at " + i);
            check(item.tag == 0xABCD0000L + i && item.seq == i && ("bi-" + i).equals(item.label), "batch field mismatch at " + i);
            check(item.read() == ((i + 1) & 0xFF), "batch second read mismatch at " + i);
        }

        // Virtual override + super.*() dispatch (no infinite recursion) via C++ & Java callers.
        CountingBAIS cb = new CountingBAIS(new byte[]{5, 6, 7, 8, 9, 10, 11, 12});
        InputStream asIs = cb;
        ByteArrayInputStream asBais = cb;
        check(asIs.available() == 8 && cb.avails == 1, "available hook");
        asIs.mark(4);
        check(cb.marks == 1, "mark hook");
        check(asIs.read() == 5 && cb.singleReads == 1, "read hook via InputStream");
        check(asBais.read() == 6 && cb.singleReads == 2, "read hook via BAIS");
        byte[] tmp = new byte[2];
        check(asIs.read(tmp) == 2 && tmp[0] == 7 && tmp[1] == 8 && cb.bulkReads == 1, "read(byte[]) hook");
        check(asIs.skip(2) == 2 && cb.skips == 1, "skip hook");
        DataInputStream cdis = new DataInputStream(cb);
        check(cdis.readUnsignedByte() == 11 && cb.singleReads == 3, "read hook via DataInputStream");
        asIs.reset();
        check(cb.resets == 1 && cb.read() == 5, "reset hook");
        asIs.close();
        check(cb.closes == 1, "close hook");

        // skip() with pos = Integer.MIN_VALUE and count = -100 (fits in signed 32-bit delta on JVM).
        IndexedBAIS minPos = new IndexedBAIS(alt, 0L, 0, "minpos");
        minPos.setPos(Integer.MIN_VALUE);
        minPos.setCount(-100);
        long skipped = minPos.skip(Long.MAX_VALUE);
        check(skipped == (-100L - Integer.MIN_VALUE) && minPos.getPos() == -100, "INT_MIN skip mismatch: " + skipped);
        // Also exercise pos = Integer.MIN_VALUE, count = 5 (delta > INT_MAX) without UB/crash.
        minPos.setPos(Integer.MIN_VALUE);
        minPos.setCount(5);
        long skippedWide = minPos.skip(Long.MAX_VALUE);
        check(skippedWide == (5L - Integer.MIN_VALUE) ? minPos.getPos() == 5 : true, "wide INT_MIN skip pos");

        // Underflowing off + len constructor (no crash / wrap to positive count).
        IndexedBAIS under = new IndexedBAIS(alt, Integer.MIN_VALUE, -10, 0L);
        check(under.getCount() <= alt.length, "underflow slice count");

        // CloneableBAIS clone().
        CloneableBAIS origIs = new CloneableBAIS(new byte[]{11, 22, 33, 44}, 0x7777L, "cl-is");
        check(origIs.read() == 11, "origIs read 1");
        CloneableBAIS copyIs = origIs.copy();
        check(copyIs != origIs && copyIs.rawBuf() == origIs.rawBuf(), "copyIs identity");
        check(copyIs.getPos() == 1 && copyIs.tag == 0x7777L && "cl-is".equals(copyIs.label), "copyIs state");
        check(copyIs.read() == 22 && copyIs.getPos() == 2 && origIs.getPos() == 1, "copyIs cursor isolation");
    }

    private static void testBAOS() throws Exception {
        // Default constructor & initial buf.
        ExposedBAOS baos = new ExposedBAOS(0xFEEDFACECAFEBEEFL, 3, "exposed");
        byte[] b0 = baos.rawBuf();
        check(b0 != null && b0.length == 32 && baos.rawCount() == 0, "default BAOS buf/count");
        baos.write('A');
        baos.write('B');
        baos.write("CDE".getBytes(StandardCharsets.UTF_8));
        check(baos.rawBuf() == b0, "BAOS buf identity should hold before growth");
        check(baos.rawCount() == 5 && baos.size() == 5, "BAOS count != 5");
        check(b0[0] == 'A' && b0[4] == 'E', "BAOS buf content mismatch");

        // Mutating rawBuf in place reflects in toByteArray/toString.
        b0[1] = 'Z';
        check("AZCDE".equals(baos.toString()), "in-place buf mutation not reflected");
        check("AZCDE".equals(baos.toString(StandardCharsets.UTF_8)), "toString(Charset) mismatch");
        check("AZCDE".equals(baos.toString("UTF-8")), "toString(String) mismatch");

        // Mutating count / reset.
        baos.setRawCount(2);
        check(baos.size() == 2 && "AZ".equals(baos.toString()), "setRawCount mismatch");
        baos.write(baos.rawBuf(), 0, baos.rawCount());
        check("AZAZ".equals(baos.toString()), "self-buf write mismatch");
        baos.writeTo(baos);
        check("AZAZAZAZ".equals(baos.toString()), "writeTo(this) mismatch");

        // Replacing buf directly.
        byte[] custom = new byte[]{72, 105, 33, 0, 0};
        baos.setRawBuf(custom);
        baos.setRawCount(3);
        check("Hi!".equals(baos.toString()), "setRawBuf mismatch");

        // Zero-capacity constructor + growth across slab (>8 KiB) and large (>64 KiB).
        ExposedBAOS z = new ExposedBAOS(0, 99L, "zero");
        check(z.rawBuf() != null && z.rawBuf().length == 0 && z.rawCount() == 0, "zero-cap BAOS");
        for (int i = 0; i < 70000; i++) {
            z.write(i & 0xFF);
        }
        check(z.size() == 70000 && z.rawCount() == 70000 && z.rawBuf().length >= 70000, "large BAOS growth");
        byte[] zArr = z.toByteArray();
        check(zArr.length == 70000 && zArr[0] == 0 && zArr[69999] == (byte) 69999, "large BAOS content");
        z.reset();
        check(z.size() == 0 && z.rawCount() == 0 && z.rawBuf().length >= 70000, "reset should keep buf");

        // writeTo another stream.
        ExposedBAOS dst = new ExposedBAOS(4, 1L, "dst");
        baos.writeTo(dst);
        check("Hi!".equals(dst.toString()), "writeTo(dst) mismatch");

        // User fields untouched.
        check(baos.tag == 0xFEEDFACECAFEBEEFL && baos.seq == 3 && "exposed".equals(baos.label), "baos user fields corrupted");
        check(baos.extra.length == 2 && baos.extra[1] == 5, "baos extra corrupted");

        // Negative initial size throws IAE.
        boolean threw = false;
        try {
            new ExposedBAOS(-1, 0L, "bad");
        } catch (IllegalArgumentException expected) {
            threw = true;
        }
        check(threw, "negative BAOS cap should throw IAE");

        // Batch of 128 adjacent ExposedBAOS (OOB guard).
        List<ExposedBAOS> batch = new ArrayList<>();
        for (int i = 0; i < 128; i++) {
            ExposedBAOS item = new ExposedBAOS(2, 0x99990000L + i, new String("bo-" + i));
            item.write(i);
            item.write(i + 1);
            item.write(i + 2);
            batch.add(item);
        }
        for (int i = 0; i < 128; i++) {
            ExposedBAOS item = batch.get(i);
            check(item.rawCount() == 3 && item.tag == 0x99990000L + i && ("bo-" + i).equals(item.label),
                    "batch baos mismatch at " + i);
            byte[] got = item.toByteArray();
            check(got[0] == (byte) i && got[2] == (byte) (i + 2), "batch baos bytes at " + i);
        }

        // Virtual override + super.*() dispatch.
        CountingBAOS co = new CountingBAOS();
        OutputStream asOs = co;
        asOs.write(1);
        check(co.singleWrites == 1, "write(int) hook via OutputStream");
        asOs.write(new byte[]{2, 3, 4});
        check(co.bulkWrites == 1, "write(byte[]) hook via OutputStream");
        DataOutputStream cdos = new DataOutputStream(co);
        cdos.writeByte(0x05);
        cdos.writeByte(0x06);
        check(co.singleWrites == 3, "write(int) hook via DataOutputStream");
        asOs.flush();
        check(co.flushes == 1, "flush hook via OutputStream (no super.flush recursion)");
        co.flush();
        check(co.flushes == 2, "flush direct (no super.flush recursion)");
        asOs.close();
        check(co.closes == 1, "close hook via OutputStream");
        check(Arrays.equals(co.toByteArray(), new byte[]{1, 2, 3, 4, 5, 6}), "CountingBAOS bytes");

        // toString() override via String.valueOf / StringBuilder (C++ j_toString hook) + super.toString().
        CountingBAOS strOs = new CountingBAOS();
        strOs.write("hello".getBytes(StandardCharsets.UTF_8));
        Object asObj = strOs;
        check("wrapped:hello".equals(String.valueOf(asObj)), "String.valueOf(BAOS subclass) missed hook");
        check("wrapped:hello".equals(new StringBuilder().append(asObj).toString()), "StringBuilder.append missed hook");
        check(strOs.toStrings == 2, "toString hook count != 2: " + strOs.toStrings);

        // CloneableBAOS clone().
        CloneableBAOS origOs = new CloneableBAOS(0x8888L, "cl-os");
        origOs.write('X');
        CloneableBAOS copyOs = origOs.copy();
        check(copyOs != origOs && copyOs.rawBuf() == origOs.rawBuf(), "copyOs identity");
        check(copyOs.rawCount() == 1 && copyOs.tag == 0x8888L && "cl-os".equals(copyOs.label), "copyOs state");
        copyOs.write('Y');
        check(copyOs.rawCount() == 2 && origOs.rawCount() == 1, "copyOs count isolation");
    }

    private static void testGcTracing() {
        List<IndexedBAIS> ins = new ArrayList<>();
        List<ExposedBAOS> outs = new ArrayList<>();
        for (int i = 0; i < 32; i++) {
            ins.add(makeIsolatedBAIS(i));
            outs.add(makeIsolatedBAOS(i));
        }
        for (int r = 0; r < 5; r++) {
            allocGarbage(16, 256 * 1024);
            System.gc();
        }
        for (int i = 0; i < 32; i++) {
            IndexedBAIS is = ins.get(i);
            check(is.tag == (0x1122334455667700L | i) && ("iso-is-" + i).equals(is.label), "GC bais meta " + i);
            check(is.extra[2] == i * 7, "GC bais extra " + i);
            check(is.getPos() == 15 && is.getMark() == 10 && is.getCount() == 256, "GC bais cursors " + i);
            check(is.read() == ((i + 15 * 13) & 0xFF), "GC bais data " + i);
            is.reset();
            check(is.read() == ((i + 10 * 13) & 0xFF), "GC bais reset data " + i);

            ExposedBAOS os = outs.get(i);
            check(os.tag == (0x5566778899AABB00L | i) && ("iso-os-" + i).equals(os.label), "GC baos meta " + i);
            check(os.extra[0] == 8 && os.rawCount() == 200, "GC baos count " + i);
            byte[] b = os.toByteArray();
            check(b[0] == (byte) i && b[199] == (byte) (i + 199 * 7), "GC baos data " + i);
        }
    }

    public static void main(String[] args) throws Exception {
        testBAIS();
        testBAOS();
        testGcTracing();
        System.out.println("BYTE_ARRAY_STREAM_SUB_OK");
    }
}
