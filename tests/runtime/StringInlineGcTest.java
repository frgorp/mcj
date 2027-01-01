import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.File;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicReference;

public final class StringInlineGcTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static String makePattern(int len, int seed) {
        char[] c = new char[len];
        for (int i = 0; i < len; i++) {
            c[i] = (char) ('a' + ((i * 7 + seed) % 26));
        }
        return String.valueOf(c);
    }

    private static void testEmptyAndBoundaries() {
        check("".isEmpty() && "".length() == 0 && "".hashCode() == 0, "empty");
        check(new String().isEmpty() && new String("").equals(""), "new empty");
        check(String.valueOf(new char[0]).equals(""), "valueOf empty char[]");
        check("abc".substring(1, 1).equals("") && "abc".substring(0, 3).equals("abc"), "sub empty/full");

        // Cover every slab size-class boundary (0..64), inline max (4075..4078),
        // medium heap backing (4077..10000), and large GcLargeObj inline tail (32767..34000).
        int[] lens = {
            0, 1, 2, 3, 4, 5, 7, 8, 9, 12, 13, 15, 16, 20, 21, 28, 32, 44, 63, 64, 65,
            127, 128, 255, 256, 257, 1024, 4075, 4076, 4077, 4078, 5000, 10000, 32768, 32769, 34000
        };
        for (int len : lens) {
            String s = makePattern(len, len & 15);
            check(s.length() == len, "len " + len);
            if (len > 0) {
                check(s.charAt(0) == (char) ('a' + (len & 15)), "first " + len);
                check(s.charAt(len - 1) == (char) ('a' + (((len - 1) * 7 + (len & 15)) % 26)), "last " + len);
            }
            // Round-trip via toCharArray, new String(char[]), getBytes/new String(byte[]), StringBuilder.
            char[] ca = s.toCharArray();
            check(ca.length == len, "toCharArray " + len);
            String s2 = new String(ca);
            check(s.equals(s2) && s2.equals(s) && s.hashCode() == s2.hashCode(), "new String(char[]) " + len);
            byte[] utf8 = s.getBytes(StandardCharsets.UTF_8);
            String s3 = new String(utf8, StandardCharsets.UTF_8);
            check(s.equals(s3) && s.compareTo(s3) == 0, "utf8 rt " + len);
            String s4 = new String(s);
            check(s.equals(s4) && s.hashCode() == s4.hashCode(), "new String(String) " + len);
            StringBuilder sb = new StringBuilder();
            sb.append(s);
            String s5 = sb.toString();
            check(s.equals(s5) && s.hashCode() == s5.hashCode(), "sb toString " + len);
            if (len >= 10) {
                String sub = s.substring(3, len - 3);
                check(sub.length() == len - 6 && sub.charAt(0) == s.charAt(3), "sub " + len);
                String sbSub = sb.substring(3, len - 3);
                check(sub.equals(sbSub), "sbSub " + len);
            }
        }
    }

    private static void testUnicodeNulAndCompareSwar() {
        // Embedded NULs must never truncate length, equals, compareTo, or UTF-8 round-trip.
        String nul = "ab\u0000cd\u0000";
        check(nul.length() == 6 && nul.charAt(2) == '\u0000' && nul.charAt(5) == '\u0000', "nul len");
        check(!nul.equals("ab") && nul.compareTo("ab") > 0, "nul cmp prefix");
        check(nul.equals(new String(nul.getBytes(StandardCharsets.UTF_8), StandardCharsets.UTF_8)), "nul utf8");
        check(nul.substring(1, 5).equals("b\u0000cd"), "nul sub");

        // BMP + supplementary surrogate pairs across > 256 char boundary (stack vs heap literal path).
        String emoji = "Z\uD83D\uDE00\u00E9\u4E2D";
        check(emoji.length() == 5, "emoji len");
        check(emoji.codePointAt(1) == 0x1F600, "emoji cp");
        check(emoji.equals(new String(emoji.getBytes(StandardCharsets.UTF_8), StandardCharsets.UTF_8)), "emoji utf8");
        check(emoji.equals(new String(emoji.toCharArray())), "emoji chars");
        check(emoji.equals(new String(new int[] { 'Z', 0x1F600, 0x00E9, 0x4E2D }, 0, 4)), "emoji cps");

        StringBuilder longUni = new StringBuilder();
        for (int i = 0; i < 80; i++) longUni.append(emoji);
        String lu = longUni.toString();
        check(lu.length() == 400, "longUni len");
        check(lu.equals(new String(lu.getBytes(StandardCharsets.UTF_8), StandardCharsets.UTF_8)), "longUni utf8");
        check(lu.substring(5, 10).equals(emoji), "longUni sub");

        // compareTo SWAR unsigned UTF-16 ordering at every offset mod 4 (incl. 0x7FFF vs 0x8000 / 0xFFFF).
        for (int len = 1; len <= 20; len++) {
            for (int diff = 0; diff < len; diff++) {
                char[] a = new char[len];
                char[] b = new char[len];
                Arrays.fill(a, 'm');
                Arrays.fill(b, 'm');
                a[diff] = '\u7FFF';
                b[diff] = '\u8000';
                String sa = String.valueOf(a);
                String sb = String.valueOf(b);
                check(sa.compareTo(sb) == -1 && sb.compareTo(sa) == 1, "swar 7fff/8000 " + len + ":" + diff);
                check(!sa.equals(sb), "ne 7fff/8000");
                b[diff] = '\uFFFF';
                String sc = String.valueOf(b);
                check(sa.compareTo(sc) < 0 && sc.compareTo(sa) > 0, "swar 7fff/ffff " + len + ":" + diff);
            }
        }
    }

    private static void testOpsInternAndConcat() {
        String s = "  Hello, World!  ";
        check(s.trim().equals("Hello, World!"), "trim");
        check(s.strip().equals("Hello, World!"), "strip");
        check(s.stripLeading().equals("Hello, World!  "), "stripLeading");
        check(s.stripTrailing().equals("  Hello, World!"), "stripTrailing");
        check("abc".concat("defghijklmno").equals("abcdefghijklmno"), "concat");
        check("".concat("xyz").equals("xyz") && "xyz".concat("").equals("xyz"), "concat empty");
        check("a/b/c/d/e/f/g".replace('/', '.').equals("a.b.c.d.e.f.g"), "replace char");
        check("foo-bar-foo-bar".replace("foo", "longer").equals("longer-bar-longer-bar"), "replace cs");
        check("AbCdEfGhIjKl".toLowerCase().equals("abcdefghijkl"), "lower");
        check("AbCdEfGhIjKl".toUpperCase().equals("ABCDEFGHIJKL"), "upper");
        check("ab".repeat(10).equals("abababababababababab"), "repeat");
        check(String.join(",", "alpha", "beta", "gamma", "delta").equals("alpha,beta,gamma,delta"), "join");

        // Multi-part string concat (mcj_str_concat) including null and primitives.
        String nullStr = null;
        String cat = "prefix:" + 42 + ":" + -9876543210123L + ":" + true + ":" + 'X' + ":" + nullStr + ":suffix";
        check(cat.equals("prefix:42:-9876543210123:true:X:null:suffix"), "cat: " + cat);

        // intern() identity across literal, inline substring, and new String.
        String lit = "interned-inline-string-literal";
        String dyn = ("xx" + "interned-inline-string-literal" + "yy").substring(2, 32);
        String copy = new String(dyn.toCharArray());
        check(dyn.intern() == lit, "intern dyn == lit");
        check(copy.intern() == lit, "intern copy == lit");
        String fresh = ("fresh_key_" + 123456789).intern();
        String fresh2 = new String(("fresh_key_" + 123456789).toCharArray()).intern();
        check(fresh == fresh2, "intern fresh");

        // Index/contains/startsWith/endsWith/subSequence.
        String h = "com.example.package.ClassName";
        check(h.startsWith("com.example") && h.endsWith("ClassName"), "starts/ends");
        check(h.indexOf("package") == 12 && h.lastIndexOf('.') == 19, "index/lastIndex");
        check(h.contains("example"), "contains");
        check(h.subSequence(4, 11).toString().equals("example"), "subSequence");

        // HashCode zero caching ("pollinating sandboxes" has Java hashCode == 0).
        String zero = "pollinating sandboxes";
        check(zero.hashCode() == 0 && zero.hashCode() == 0, "zero hash");
        check(zero.equals(new String(zero)), "zero hash equals");
        // Integer.MIN_VALUE hashCode caching ("polygenelubricants").
        String minH = "polygenelubricants";
        check(minH.hashCode() == Integer.MIN_VALUE && minH.hashCode() == Integer.MIN_VALUE, "min hash");

        // StringBuilder growth & self-consistency.
        StringBuilder sb = new StringBuilder(4);
        for (int i = 0; i < 500; i++) sb.append("item").append(i).append(';');
        String built = sb.toString();
        check(built.startsWith("item0;item1;") && built.endsWith("item499;"), "sb grow");
        sb.setLength(12);
        check(sb.toString().equals("item0;item1;"), "sb truncate");
        check(built.endsWith("item499;"), "built string immutable after sb mutate");
    }

    private static void testConcurrentAndGcStress() throws Exception {
        // Long-lived survivors across all tiers (inline slab, medium heap, large inline mmap).
        final int N = 256;
        final String[] shared = new String[N];
        final int[] expectedHash = new int[N];
        for (int i = 0; i < N; i++) {
            int len = (i % 64 == 0) ? 33000 : ((i % 16 == 0) ? 5000 : (i * 5 + 1));
            String s = makePattern(len, i);
            shared[i] = s;
            // Compute hash manually without touching s.hashCode() so threads race on lazy init.
            int h = 0;
            for (int k = 0; k < len; k++) h = h * 31 + s.charAt(k);
            expectedHash[i] = h;
        }

        final int threads = 4;
        final CountDownLatch start = new CountDownLatch(1);
        final CountDownLatch done = new CountDownLatch(threads);
        final AtomicReference<Throwable> err = new AtomicReference<>();
        for (int t = 0; t < threads; t++) {
            final int tid = t;
            new Thread(() -> {
                try {
                    start.await();
                    for (int r = 0; r < 40; r++) {
                        for (int i = 0; i < N; i++) {
                            String s = shared[i];
                            int h = s.hashCode();
                            if (h != expectedHash[i]) throw new AssertionError("hash mismatch " + i);
                            String peer = makePattern(s.length(), i);
                            if (!s.equals(peer) || !peer.equals(s) || s.compareTo(peer) != 0) {
                                throw new AssertionError("eq mismatch " + i);
                            }
                            if (s.length() > 8) {
                                String sub = s.substring(1, Math.min(s.length() - 1, 200));
                                if (sub.charAt(0) != s.charAt(1)) throw new AssertionError("sub mismatch");
                            }
                        }
                        // Churn temporary inline strings + StringBuilders to force STW GC cycles.
                        StringBuilder tmp = new StringBuilder();
                        for (int j = 0; j < 200; j++) {
                            String p = "churn_" + tid + "_" + r + "_" + j + "_0123456789abcdef";
                            tmp.append(p.substring(2, 24));
                        }
                        if (tmp.length() != 200 * 22) throw new AssertionError("tmp len");
                    }
                } catch (Throwable ex) {
                    err.compareAndSet(null, ex);
                } finally {
                    done.countDown();
                }
            }).start();
        }
        start.countDown();
        done.await();
        if (err.get() != null) throw new AssertionError("worker failed", err.get());

        // Single-threaded GC survivor check after explicit churn.
        List<String> keep = new ArrayList<>();
        for (int i = 0; i < 64; i++) keep.add(makePattern(i * 100 + 13, i + 3));
        for (int r = 0; r < 20000; r++) {
            String a = "gc_temp_" + r + "_abcdefghijklmnopqrstuvwxyz";
            String b = a.substring(4, 28) + "_tail_" + r;
            if (b.length() < 30) throw new AssertionError("b len");
        }
        for (int i = 0; i < 64; i++) {
            check(keep.get(i).equals(makePattern(i * 100 + 13, i + 3)), "gc survivor " + i);
        }
    }

    private static String makeUnpinnedFilePath(int i) {
        return new File("/virtual/unpinned/path/segment_exceeding_sso_" + i).getPath();
    }

    private static String makeUnpinnedBaosString(byte[] payload, int initCap, int len, boolean explicitUtf8) throws Exception {
        ByteArrayOutputStream baos = new ByteArrayOutputStream(initCap);
        baos.write(payload, 0, len);
        return explicitUtf8 ? baos.toString("UTF-8") : baos.toString();
    }

    private static String makeUnpinnedDisUtf(byte[] encoded) throws Exception {
        DataInputStream dis = new DataInputStream(new ByteArrayInputStream(encoded));
        return dis.readUTF();
    }

    private static void testUnpinnedSourceSnapshotUnderGc() throws Exception {
        // Exercise mcj_str_from_utf8 on tail-called File.getPath() (>15 B out-of-SSO std::string).
        for (int i = 0; i < 8000; i++) {
            String p = makeUnpinnedFilePath(i);
            String expected = "/virtual/unpinned/path/segment_exceeding_sso_" + i;
            if (!p.equals(expected)) throw new AssertionError("file path mismatch at " + i);
        }

        // Exercise mcj_str_from_utf8 on medium malloc-backed ByteArrayOutputStream (16384 initCap):
        // both small-tier output (<= 4076) and large-tier output (> 32768).
        byte[] payload = new byte[40000];
        for (int i = 0; i < payload.length; i++) payload[i] = (byte) ('a' + (i % 26));
        String expSmall = new String(payload, 0, 120, StandardCharsets.UTF_8);
        String expLarge = new String(payload, 0, 40000, StandardCharsets.UTF_8);
        for (int i = 0; i < 2000; i++) {
            String s = makeUnpinnedBaosString(payload, 16384, 120, (i & 1) == 0);
            if (!s.equals(expSmall)) throw new AssertionError("baos small mismatch at " + i);
        }
        for (int i = 0; i < 250; i++) {
            String s = makeUnpinnedBaosString(payload, 16384, 40000, (i & 1) == 0);
            if (s.length() != 40000 || s.charAt(0) != 'a' || s.charAt(39999) != expLarge.charAt(39999)) {
                throw new AssertionError("baos large mismatch at " + i);
            }
        }

        // Exercise mcj_str_from_mutf8 on DataInputStream.readUTF() with > 32768 ASCII bytes
        // (medium malloc-backed byte[] -> large-tier McjString GcLargeObj mmap).
        byte[] encoded = new byte[2 + 40000];
        encoded[0] = (byte) ((40000 >> 8) & 0xFF);
        encoded[1] = (byte) (40000 & 0xFF);
        System.arraycopy(payload, 0, encoded, 2, 40000);
        for (int i = 0; i < 250; i++) {
            String s = makeUnpinnedDisUtf(encoded);
            if (s.length() != 40000 || s.charAt(12345) != expLarge.charAt(12345) ||
                s.charAt(39999) != expLarge.charAt(39999)) {
                throw new AssertionError("dis readUTF mismatch at " + i);
            }
        }
    }

    public static void main(String[] args) throws Exception {
        testEmptyAndBoundaries();
        testUnicodeNulAndCompareSwar();
        testOpsInternAndConcat();
        testUnpinnedSourceSnapshotUnderGc();
        testConcurrentAndGcStress();
        System.out.println("STRING_INLINE_GC_OK");
    }
}
