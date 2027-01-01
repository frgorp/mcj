import java.io.ByteArrayOutputStream;
import java.io.Closeable;
import java.io.IOException;
import java.io.ObjectOutputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.Arrays;
import java.util.Base64;

// Regression tests for java.io.ObjectOutputStream Java Object Serialization Stream
// Protocol framing (STREAM_MAGIC/STREAM_VERSION and 1024-byte TC_BLOCKDATA /
// TC_BLOCKDATALONG blocks matching OpenJDK BlockDataOutputStream byte-for-byte).
public final class ObjectOutputStreamTest {
    private static final int MAX_BLOCK = 1024;
    private static final byte[] STREAM_HEADER = new byte[] {
        (byte) 0xAC, (byte) 0xED, 0x00, 0x05
    };

    private static void check(boolean cond, String msg) {
        if (!cond) {
            throw new AssertionError("FAIL: " + msg);
        }
    }

    private static byte[] pattern(int len, int seed) {
        byte[] out = new byte[len];
        for (int i = 0; i < len; i++) {
            out[i] = (byte) ((i * 31 + seed) & 0xFF);
        }
        return out;
    }

    private static void appendBlock(ByteArrayOutputStream dst, byte[] src, int off, int len) {
        if (len <= 0) {
            return;
        }
        if (len <= 0xFF) {
            dst.write(0x77);
            dst.write(len & 0xFF);
        } else {
            dst.write(0x7A);
            dst.write((len >>> 24) & 0xFF);
            dst.write((len >>> 16) & 0xFF);
            dst.write((len >>> 8) & 0xFF);
            dst.write(len & 0xFF);
        }
        dst.write(src, off, len);
    }

    private static byte[] expectedFramed(byte[] raw) {
        ByteArrayOutputStream dst = new ByteArrayOutputStream();
        dst.write(STREAM_HEADER, 0, STREAM_HEADER.length);
        int off = 0;
        while (off < raw.length) {
            int chunk = Math.min(MAX_BLOCK, raw.length - off);
            appendBlock(dst, raw, off, chunk);
            off += chunk;
        }
        return dst.toByteArray();
    }

    private static void checkBytes(byte[] actual, byte[] expected, String label) {
        if (!Arrays.equals(actual, expected)) {
            int mismatch = -1;
            int minLen = Math.min(actual.length, expected.length);
            for (int i = 0; i < minLen; i++) {
                if (actual[i] != expected[i]) {
                    mismatch = i;
                    break;
                }
            }
            throw new AssertionError(
                "FAIL: " + label + " len actual=" + actual.length
                + " expected=" + expected.length + " firstDiff=" + mismatch
                + (mismatch >= 0
                    ? (" actual=0x" + Integer.toHexString(actual[mismatch] & 0xFF)
                       + " expected=0x" + Integer.toHexString(expected[mismatch] & 0xFF))
                    : ""));
        }
    }

    private static void testEmptyAndLifecycle() throws IOException {
        ByteArrayOutputStream baos = new ByteArrayOutputStream();
        ObjectOutputStream oos = new ObjectOutputStream(baos);
        checkBytes(baos.toByteArray(), STREAM_HEADER, "ctor header");
        oos.flush();
        checkBytes(baos.toByteArray(), STREAM_HEADER, "empty flush");
        oos.close();
        checkBytes(baos.toByteArray(), STREAM_HEADER, "empty close");
        oos.close();
        checkBytes(baos.toByteArray(), STREAM_HEADER, "empty double close");

        boolean threwNullCtor = false;
        try {
            new ObjectOutputStream(null);
        } catch (NullPointerException e) {
            threwNullCtor = true;
        }
        check(threwNullCtor, "null ctor must throw NPE");

        ByteArrayOutputStream b2 = new ByteArrayOutputStream();
        try (ObjectOutputStream o2 = new ObjectOutputStream(b2)) {
            boolean threwNullBuf = false;
            try {
                o2.write((byte[]) null);
            } catch (NullPointerException e) {
                threwNullBuf = true;
            }
            check(threwNullBuf, "write(null) must throw NPE");

            boolean threwOob1 = false;
            try {
                o2.write(new byte[4], -1, 1);
            } catch (IndexOutOfBoundsException e) {
                threwOob1 = true;
            }
            check(threwOob1, "write(neg off) must throw IOOBE");

            boolean threwOob2 = false;
            try {
                o2.write(new byte[4], 2, 3);
            } catch (IndexOutOfBoundsException e) {
                threwOob2 = true;
            }
            check(threwOob2, "write(off+len>length) must throw IOOBE");

            o2.write(new byte[4], 1, 0);
            o2.write(42);
        }
        checkBytes(b2.toByteArray(), expectedFramed(new byte[] { 42 }), "try-with-resources");
    }

    private static void testBlockBoundaries() throws IOException {
        int[] lens = new int[] {
            0, 1, 2, 254, 255, 256, 257, 1022, 1023, 1024, 1025, 1279, 1280, 2048, 2049, 3000
        };
        for (int len : lens) {
            byte[] data = pattern(len, len * 7 + 3);
            ByteArrayOutputStream baos = new ByteArrayOutputStream();
            ObjectOutputStream oos = new ObjectOutputStream(baos);
            oos.write(data);
            if (len == 1024) {
                // Direct bulk write of >= 1024 bytes when pos == 0 emits immediately.
                checkBytes(baos.toByteArray(), expectedFramed(data), "bulk 1024 pre-flush");
            }
            oos.close();
            checkBytes(baos.toByteArray(), expectedFramed(data), "bulk len=" + len);

            // Slice write with non-zero offset.
            byte[] padded = new byte[len + 11];
            System.arraycopy(data, 0, padded, 5, len);
            ByteArrayOutputStream baosSlice = new ByteArrayOutputStream();
            ObjectOutputStream oosSlice = new ObjectOutputStream(baosSlice);
            oosSlice.write(padded, 5, len);
            oosSlice.close();
            checkBytes(baosSlice.toByteArray(), expectedFramed(data), "slice len=" + len);
        }

        // Single-byte writes of exactly 1024 stay buffered until flush/close.
        byte[] b1024 = pattern(1024, 99);
        ByteArrayOutputStream baosSingle = new ByteArrayOutputStream();
        ObjectOutputStream oosSingle = new ObjectOutputStream(baosSingle);
        for (int i = 0; i < b1024.length; i++) {
            oosSingle.write(b1024[i] & 0xFF);
        }
        checkBytes(baosSingle.toByteArray(), STREAM_HEADER, "single-byte 1024 pre-flush");
        oosSingle.flush();
        checkBytes(baosSingle.toByteArray(), expectedFramed(b1024), "single-byte 1024 post-flush");
        oosSingle.close();

        // Prefix (4) + 1020 stays buffered at pos == 1024 until flush.
        byte[] p1020 = pattern(1020, 13);
        ByteArrayOutputStream baosMix = new ByteArrayOutputStream();
        ObjectOutputStream oosMix = new ObjectOutputStream(baosMix);
        oosMix.writeInt(0x11223344);
        oosMix.write(p1020);
        checkBytes(baosMix.toByteArray(), STREAM_HEADER, "4+1020 pre-flush");
        byte[] p2048 = pattern(2048, 29);
        oosMix.write(p2048);
        oosMix.close();
        ByteArrayOutputStream rawMix = new ByteArrayOutputStream();
        rawMix.write(0x11);
        rawMix.write(0x22);
        rawMix.write(0x33);
        rawMix.write(0x44);
        rawMix.write(p1020, 0, p1020.length);
        rawMix.write(p2048, 0, p2048.length);
        checkBytes(baosMix.toByteArray(), expectedFramed(rawMix.toByteArray()), "4+1020+2048");
    }

    private static void testExplicitFlushSplits() throws IOException {
        byte[] a = pattern(10, 1);
        byte[] b = pattern(300, 2);
        byte[] c = pattern(5, 3);
        ByteArrayOutputStream baos = new ByteArrayOutputStream();
        ObjectOutputStream oos = new ObjectOutputStream(baos);
        oos.write(a);
        oos.flush();
        oos.flush(); // no-op when empty
        oos.write(b);
        oos.flush();
        oos.write(c);
        oos.close();

        ByteArrayOutputStream exp = new ByteArrayOutputStream();
        exp.write(STREAM_HEADER, 0, STREAM_HEADER.length);
        appendBlock(exp, a, 0, a.length);
        appendBlock(exp, b, 0, b.length);
        appendBlock(exp, c, 0, c.length);
        checkBytes(baos.toByteArray(), exp.toByteArray(), "explicit flush splits");
    }

    private static void testPrimitivesAndStrings() throws IOException {
        ByteArrayOutputStream baos = new ByteArrayOutputStream();
        ObjectOutputStream oos = new ObjectOutputStream(baos);
        oos.writeBoolean(true);
        oos.writeBoolean(false);
        oos.writeByte(0x1AB);
        oos.writeShort(0x1234);
        oos.writeChar('\u5678');
        oos.writeInt(0x89ABCDEF);
        oos.writeLong(0x0123456789ABCDEFL);
        oos.writeFloat(-0.0f);
        oos.writeFloat(Float.intBitsToFloat(0x7FC01234)); // canonicalized NaN
        oos.writeDouble(-0.0d);
        oos.writeDouble(Double.longBitsToDouble(0x7FF8123456789ABCL)); // canonicalized NaN
        oos.writeBytes("A\u0142"); // low bytes 0x41, 0x42
        oos.writeChars("A\u0142"); // 0x00 0x41 0x01 0x42
        oos.writeUTF("a\u0000\u00e9\u20ac\ud83d\ude00");
        oos.close();

        byte[] raw = new byte[] {
            1, 0,
            (byte) 0xAB,
            0x12, 0x34,
            0x56, 0x78,
            (byte) 0x89, (byte) 0xAB, (byte) 0xCD, (byte) 0xEF,
            0x01, 0x23, 0x45, 0x67, (byte) 0x89, (byte) 0xAB, (byte) 0xCD, (byte) 0xEF,
            (byte) 0x80, 0x00, 0x00, 0x00,
            0x7F, (byte) 0xC0, 0x00, 0x00,
            (byte) 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x7F, (byte) 0xF8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x41, 0x42,
            0x00, 0x41, 0x01, 0x42,
            // Modified UTF-8 length = 1 + 2 + 2 + 3 + 3 + 3 = 14
            0x00, 0x0E,
            0x61,
            (byte) 0xC0, (byte) 0x80,
            (byte) 0xC3, (byte) 0xA9,
            (byte) 0xE2, (byte) 0x82, (byte) 0xAC,
            (byte) 0xED, (byte) 0xA0, (byte) 0xBD,
            (byte) 0xED, (byte) 0xB8, (byte) 0x80
        };
        checkBytes(baos.toByteArray(), expectedFramed(raw), "primitives and strings");

        // Primitives and UTF straddling the 1024-byte boundary.
        byte[] prefix = pattern(1021, 55);
        ByteArrayOutputStream baosStraddle = new ByteArrayOutputStream();
        ObjectOutputStream oosStraddle = new ObjectOutputStream(baosStraddle);
        oosStraddle.write(prefix);
        oosStraddle.writeInt(0xDEADBEEF);
        oosStraddle.writeLong(0x0F1E2D3C4B5A6978L);
        oosStraddle.writeUTF("\u20ac\u00e9");
        oosStraddle.close();

        ByteArrayOutputStream rawStraddle = new ByteArrayOutputStream();
        rawStraddle.write(prefix, 0, prefix.length);
        rawStraddle.write(new byte[] {
            (byte) 0xDE, (byte) 0xAD, (byte) 0xBE, (byte) 0xEF,
            0x0F, 0x1E, 0x2D, 0x3C, 0x4B, 0x5A, 0x69, 0x78,
            0x00, 0x05,
            (byte) 0xE2, (byte) 0x82, (byte) 0xAC,
            (byte) 0xC3, (byte) 0xA9
        }, 0, 19);
        checkBytes(baosStraddle.toByteArray(), expectedFramed(rawStraddle.toByteArray()), "straddle 1024");
    }

    private static void testPolymorphicAndDigest() throws Exception {
        ByteArrayOutputStream baos = new ByteArrayOutputStream();
        ObjectOutputStream oos = new ObjectOutputStream(baos);
        OutputStream asOs = oos;
        Closeable asCloseable = oos;
        byte[] name = "apply".getBytes(StandardCharsets.UTF_8);
        oos.writeInt(name.length);
        asOs.write(name);
        oos.writeShort(6); // invokeStatic
        oos.writeByte(8);  // methodType tag
        oos.writeInt(0);
        asOs.flush();
        asCloseable.close();

        byte[] serialized = baos.toByteArray();
        ByteArrayOutputStream raw = new ByteArrayOutputStream();
        raw.write(new byte[] { 0, 0, 0, 5 }, 0, 4);
        raw.write(name, 0, name.length);
        raw.write(new byte[] { 0, 6, 8, 0, 0, 0, 0 }, 0, 7);
        checkBytes(serialized, expectedFramed(raw.toByteArray()), "polymorphic write");

        MessageDigest md = MessageDigest.getInstance("SHA-1");
        String b64 = Base64.getUrlEncoder().withoutPadding().encodeToString(md.digest(serialized));
        MessageDigest mdExp = MessageDigest.getInstance("SHA-1");
        String b64Exp = Base64.getUrlEncoder().withoutPadding().encodeToString(mdExp.digest(expectedFramed(raw.toByteArray())));
        check(b64.equals(b64Exp), "sha1 base64url mismatch: " + b64 + " vs " + b64Exp);
    }

    public static void main(String[] args) throws Exception {
        testEmptyAndLifecycle();
        testBlockBoundaries();
        testExplicitFlushSplits();
        testPrimitivesAndStrings();
        testPolymorphicAndDigest();
        System.out.println("OBJECT_OUTPUT_STREAM_OK");
    }
}
