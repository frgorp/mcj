import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOError;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.URI;
import java.nio.ByteBuffer;
import java.nio.MappedByteBuffer;
import java.nio.channels.Channels;
import java.nio.channels.FileChannel;
import java.nio.channels.SeekableByteChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.DirectoryIteratorException;
import java.nio.file.DirectoryStream;
import java.nio.file.FileSystem;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.text.BreakIterator;
import java.time.DateTimeException;
import java.time.Duration;
import java.time.LocalDateTime;
import java.util.ArrayList;
import java.util.Collections;
import java.util.EnumSet;
import java.util.List;
import java.util.Locale;
import java.util.Spliterator;
import java.util.Spliterators;
import java.util.concurrent.TimeUnit;
import java.util.jar.Attributes;
import java.util.jar.JarEntry;
import java.util.jar.JarOutputStream;
import java.util.jar.Manifest;
import java.util.zip.Adler32;
import java.util.zip.CRC32;
import java.util.zip.Checksum;
import java.util.zip.Deflater;
import java.util.zip.Inflater;
import java.util.zip.InflaterInputStream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipException;
import java.util.zip.ZipInputStream;

public class TurbineStdlibTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static void testLocalDateTime() {
        LocalDateTime t = LocalDateTime.of(2010, 1, 1, 0, 0, 0);
        check(t.getYear() == 2010 && t.getMonthValue() == 1 && t.getDayOfMonth() == 1, "ldt date");
        check(t.getHour() == 0 && t.getMinute() == 0 && t.getSecond() == 0 && t.getNano() == 0, "ldt time");
        check("2010-01-01T00:00".equals(t.toString()), "ldt toString 0s: " + t);

        LocalDateTime t2 = LocalDateTime.of(2024, 2, 29, 13, 45, 7, 123000000);
        check("2024-02-29T13:45:07.123".equals(t2.toString()), "ldt toString leap ms: " + t2);
        LocalDateTime t3 = LocalDateTime.of(2024, 2, 29, 13, 45, 7, 123456000);
        check("2024-02-29T13:45:07.123456".equals(t3.toString()), "ldt toString us: " + t3);
        LocalDateTime t4 = LocalDateTime.of(2024, 2, 29, 13, 45, 7, 123456789);
        check("2024-02-29T13:45:07.123456789".equals(t4.toString()), "ldt toString ns: " + t4);

        check(t.equals(LocalDateTime.of(2010, 1, 1, 0, 0)), "ldt eq 5-arg");
        check(t.hashCode() == LocalDateTime.of(2010, 1, 1, 0, 0, 0).hashCode(), "ldt hash");
        check(t.compareTo(t2) < 0 && t2.compareTo(t) > 0 && t.compareTo(t) == 0, "ldt cmp");
        check(LocalDateTime.now().getYear() >= 2020, "ldt now");

        boolean threw = false;
        try { LocalDateTime.of(2023, 2, 29, 0, 0, 0); } catch (DateTimeException e) { threw = true; }
        check(threw, "ldt non-leap Feb 29");
        threw = false;
        try { LocalDateTime.of(2023, 13, 1, 0, 0, 0); } catch (DateTimeException e) { threw = true; }
        check(threw, "ldt month 13");
        threw = false;
        try { LocalDateTime.of(2023, 1, 1, 24, 0, 0); } catch (DateTimeException e) { threw = true; }
        check(threw, "ldt hour 24");
    }

    private static void testDuration() {
        check(Duration.ZERO.isZero() && !Duration.ZERO.isNegative(), "dur zero");
        check("PT0S".equals(Duration.ZERO.toString()), "dur zero str");
        check(Duration.ofNanos(0) == Duration.ZERO, "dur zero singleton");

        Duration d1 = Duration.ofNanos(1_500_000_000L);
        check(d1.getSeconds() == 1L && d1.getNano() == 500_000_000, "dur 1.5s");
        check(d1.toNanos() == 1_500_000_000L && d1.toMillis() == 1500L, "dur toNanos/toMillis");
        check(!d1.isZero() && !d1.isNegative(), "dur pos");
        check("PT1.5S".equals(d1.toString()), "dur 1.5s str: " + d1);

        Duration dn = Duration.ofNanos(-1L);
        check(dn.getSeconds() == -1L && dn.getNano() == 999_999_999, "dur -1ns norm");
        check(dn.toNanos() == -1L && dn.isNegative() && !dn.isZero(), "dur -1ns vals");
        check("PT-0.000000001S".equals(dn.toString()), "dur -1ns str: " + dn);

        Duration dm = Duration.ofMillis(-1500L);
        check(dm.getSeconds() == -2L && dm.getNano() == 500_000_000, "dur -1500ms");
        check("PT-1.5S".equals(dm.toString()), "dur -1.5s str: " + dm);

        Duration dh = Duration.ofSeconds(3661, 500_000_000);
        check("PT1H1M1.5S".equals(dh.toString()), "dur 1h1m1.5s str: " + dh);
        check(dn.compareTo(Duration.ZERO) < 0 && d1.compareTo(Duration.ZERO) > 0, "dur cmp");
        check(Duration.ofMillis(1500).equals(d1), "dur eq");

        boolean threw = false;
        try { Duration.ofSeconds(Long.MAX_VALUE, 1_000_000_000L); } catch (ArithmeticException e) { threw = true; }
        check(threw, "dur ofSeconds overflow");
        threw = false;
        try { Duration.ofSeconds(Long.MAX_VALUE).toNanos(); } catch (ArithmeticException e) { threw = true; }
        check(threw, "dur toNanos overflow");
    }

    private static void testJarAndZip() throws IOException {
        LocalDateTime ts = LocalDateTime.of(2010, 1, 1, 0, 0, 0);
        ByteArrayOutputStream baos = new ByteArrayOutputStream();
        try (JarOutputStream jos = new JarOutputStream(baos)) {
            byte[] data = "hello jar".getBytes(StandardCharsets.UTF_8);
            CRC32 crc = new CRC32();
            crc.update(data);
            JarEntry je = new JarEntry("a/b.txt");
            je.setTimeLocal(ts);
            check(ts.equals(je.getTimeLocal()), "je getTimeLocal");
            je.setMethod(ZipEntry.STORED);
            je.setSize(data.length);
            je.setCrc(crc.getValue());
            jos.putNextEntry(je);
            jos.write(data);

            JarEntry je2 = new JarEntry("c.txt");
            je2.setTimeLocal(LocalDateTime.of(2025, 6, 15, 10, 20, 30));
            je2.setMethod(ZipEntry.DEFLATED);
            jos.putNextEntry(je2);
            jos.write("deflated".getBytes(StandardCharsets.UTF_8));
        }
        byte[] jarBytes = baos.toByteArray();
        // Verify LFH version=10 (STORED), UTF-8 flag=0x0800, DOS date=0x3c21, and 0xCAFE extra on first entry
        check(jarBytes[0] == 'P' && jarBytes[1] == 'K' && jarBytes[2] == 3 && jarBytes[3] == 4, "jar sig");
        check((jarBytes[4] & 0xFF) == 10 && jarBytes[5] == 0, "jar STORED ver 10");
        check(jarBytes[6] == 0 && (jarBytes[7] & 0xFF) == 0x08, "jar utf8 flag");
        check((jarBytes[12] & 0xFF) == 0x21 && (jarBytes[13] & 0xFF) == 0x3C, "jar dos date 2010-01-01");
        int nlen = (jarBytes[26] & 0xFF) | ((jarBytes[27] & 0xFF) << 8);
        int elen = (jarBytes[28] & 0xFF) | ((jarBytes[29] & 0xFF) << 8);
        check(nlen == 7 && elen == 4, "jar extra len=4");
        check((jarBytes[30 + nlen] & 0xFF) == 0xFE && (jarBytes[30 + nlen + 1] & 0xFF) == 0xCA, "jar 0xCAFE magic");

        // JarOutputStream with Manifest
        ByteArrayOutputStream mbaos = new ByteArrayOutputStream();
        Manifest mf = new Manifest();
        mf.getMainAttributes().put(Attributes.Name.MANIFEST_VERSION, "1.0");
        mf.getMainAttributes().putValue("Created-By", "mcj-test");
        try (JarOutputStream jos = new JarOutputStream(mbaos, mf)) {
            JarEntry je = new JarEntry("x");
            jos.putNextEntry(je);
            jos.write(new byte[]{1, 2, 3});
        }
        try (ZipInputStream zis = new ZipInputStream(new ByteArrayInputStream(mbaos.toByteArray()))) {
            ZipEntry e1 = zis.getNextEntry();
            check(e1 != null && "META-INF/MANIFEST.MF".equals(e1.getName()), "jar manifest entry");
            String mstr = new String(zis.readAllBytes(), StandardCharsets.UTF_8);
            check(mstr.contains("Manifest-Version: 1.0") && mstr.contains("Created-By: mcj-test"), "jar manifest body");
            ZipEntry e2 = zis.getNextEntry();
            check(e2 != null && "x".equals(e2.getName()), "jar second entry");
            check(zis.readAllBytes().length == 3, "jar second len");
        }

        // Checksum interface dispatch
        byte[] payload = "The quick brown fox".getBytes(StandardCharsets.UTF_8);
        Checksum c1 = new CRC32();
        c1.update(payload[0]);
        c1.update(payload, 1, payload.length - 1);
        check(c1.getValue() == 0xB74574DEL, "crc32 via Checksum: " + Long.toHexString(c1.getValue()));
        c1.reset();
        check(c1.getValue() == 0L, "crc32 reset");
        Checksum c2 = new Adler32();
        c2.update(payload, 0, payload.length);
        check(c2.getValue() == 0x452E0714L, "adler32 via Checksum: " + Long.toHexString(c2.getValue()));

        // InflaterInputStream with nowrap=true
        byte[] orig = "repeated repeated repeated deflate payload 12345".getBytes(StandardCharsets.UTF_8);
        Deflater def = new Deflater(Deflater.DEFAULT_COMPRESSION, true);
        def.setInput(orig);
        def.finish();
        byte[] comp = new byte[256];
        int clen = def.deflate(comp);
        def.end();
        byte[] compExact = new byte[clen];
        System.arraycopy(comp, 0, compExact, 0, clen);
        Inflater inf = new Inflater(true);
        try (InflaterInputStream iis = new InflaterInputStream(new ByteArrayInputStream(compExact), inf)) {
            byte[] dec = iis.readAllBytes();
            check(new String(dec, StandardCharsets.UTF_8).equals(new String(orig, StandardCharsets.UTF_8)), "inflater nowrap");
        }
        // Caller-supplied inflater must still be usable / endable
        inf.end();
    }

    private static void testNioAndPaths() throws IOException {
        Path dir = Files.createTempDirectory("mcj-fr28-test");
        try {
            Path sub = dir.resolve(Path.of("hello.txt"));
            FileSystem fs = sub.getFileSystem();
            check(fs != null && fs.isOpen() && "/".equals(fs.getSeparator()), "path getFileSystem");
            URI uri = sub.toFile().toURI();
            check("file".equals(uri.getScheme()), "file toURI");

            // Files.newByteChannel (varargs)
            try (SeekableByteChannel ch = Files.newByteChannel(sub,
                    StandardOpenOption.CREATE, StandardOpenOption.WRITE, StandardOpenOption.READ, StandardOpenOption.TRUNCATE_EXISTING)) {
                check(ch.isOpen(), "sbc open");
                ch.write(ByteBuffer.wrap("abcdefghij".getBytes(StandardCharsets.UTF_8)));
                check(ch.size() == 10 && ch.position() == 10, "sbc size/pos");
                ch.position(2);
                ByteBuffer buf = ByteBuffer.allocate(4);
                check(ch.read(buf) == 4, "sbc read");
                check("cdef".equals(new String(buf.array(), StandardCharsets.UTF_8)), "sbc read data");
                ch.truncate(5);
                check(ch.size() == 5 && ch.position() == 5, "sbc truncate");
            }
            // Files.newByteChannel (Set overload) + Channels.newInputStream / newOutputStream
            try (SeekableByteChannel ch = Files.newByteChannel(sub, EnumSet.of(StandardOpenOption.READ));
                 InputStream cis = Channels.newInputStream(ch)) {
                check(ch.size() == 5 && cis.available() == 5, "sbc set/channels avail");
                check("abcde".equals(new String(cis.readAllBytes(), StandardCharsets.UTF_8)), "channels is read");
            }
            Path chOut = dir.resolve(Path.of("out.txt"));
            try (SeekableByteChannel ch = Files.newByteChannel(chOut,
                    StandardOpenOption.CREATE, StandardOpenOption.WRITE, StandardOpenOption.TRUNCATE_EXISTING);
                 OutputStream cos = Channels.newOutputStream(ch)) {
                cos.write("xyz".getBytes(StandardCharsets.UTF_8));
            }
            check("xyz".equals(Files.readString(chOut)), "channels os write");
            Files.deleteIfExists(chOut);

            // MappedByteBuffer covariant fluent position/limit
            try (FileChannel fc = FileChannel.open(sub, StandardOpenOption.READ)) {
                MappedByteBuffer mbb = fc.map(FileChannel.MapMode.READ_ONLY, 0, 5);
                MappedByteBuffer m2 = mbb.position(1);
                MappedByteBuffer m3 = m2.limit(4);
                check(m3.remaining() == 3 && m3.get() == 'b', "mbb fluent");
            }

            // Files.newDirectoryStream
            List<String> names = new ArrayList<>();
            try (DirectoryStream<Path> ds = Files.newDirectoryStream(dir)) {
                for (Path p : ds) names.add(p.getFileName().toString());
            }
            check(Collections.singletonList("hello.txt").equals(names), "newDirectoryStream: " + names);
        } finally {
            Files.deleteIfExists(dir.resolve("hello.txt"));
            Files.deleteIfExists(dir);
        }
    }

    private static void testBreakIteratorAndMisc() {
        BreakIterator bi = BreakIterator.getLineInstance(Locale.US);
        bi.setText("hello world-test\nend");
        List<Integer> pts = new ArrayList<>();
        pts.add(bi.first());
        for (int b = bi.next(); b != BreakIterator.DONE; b = bi.next()) pts.add(b);
        check(pts.get(0) == 0 && pts.get(pts.size() - 1) == 20, "bi line endpoints: " + pts);
        check(pts.contains(6) && pts.contains(12) && pts.contains(17), "bi line points: " + pts);
        check(bi.last() == 20 && bi.previous() == 17, "bi last/prev");
        check(bi.following(1) == 6 && bi.preceding(10) == 6, "bi fol/prec");
        check(bi.isBoundary(6) && !bi.isBoundary(2), "bi isBoundary");

        BreakIterator ci = BreakIterator.getCharacterInstance();
        ci.setText("ab");
        check(ci.first() == 0 && ci.next() == 1 && ci.next() == 2 && ci.next() == BreakIterator.DONE, "bi char");

        TimeUnit[] units = TimeUnit.values();
        check(units.length == 7 && units[0] == TimeUnit.NANOSECONDS && units[6] == TimeUnit.DAYS, "TimeUnit.values");

        Spliterator<String> es = Spliterators.emptySpliterator();
        check(es.estimateSize() == 0L && !es.tryAdvance(x -> {}), "emptySpliterator");

        IOException ioe = new IOException("boom");
        DirectoryIteratorException die = new DirectoryIteratorException(ioe);
        check(die.getCause() == ioe, "DirectoryIteratorException.getCause");
        IOError ioerr = new IOError(ioe);
        check(ioerr.getCause() == ioe, "IOError.getCause");
        ZipException ze = new ZipException("bad");
        check("bad".equals(ze.getMessage()), "ZipException.getMessage");
        String jh = System.getProperty("java.home");
        check(jh == null || !jh.isEmpty(), "java.home non-empty when set");
    }

    @SuppressWarnings("deprecation")
    private static void testRuntimeVersion() {
        Runtime.Version cur = Runtime.version();
        check(cur != null && cur.feature() >= 17, "Runtime.version feature");

        Runtime.Version v = Runtime.Version.parse("21.0.2.1-ea+7-LTS");
        check(v.feature() == 21 && v.interim() == 0 && v.update() == 2 && v.patch() == 1, "v components");
        check(v.major() == 21 && v.minor() == 0 && v.security() == 2, "v legacy accessors");
        check(List.of(21, 0, 2, 1).equals(v.version()), "v.version()");
        check("ea".equals(v.pre().orElse(null)), "v.pre()");
        check(Integer.valueOf(7).equals(v.build().orElse(null)), "v.build()");
        check("LTS".equals(v.optional().orElse(null)), "v.optional()");
        check("21.0.2.1-ea+7-LTS".equals(v.toString()), "v.toString(): " + v);

        Runtime.Version vOptOnly = Runtime.Version.parse("21+-opt.1");
        check(!vOptOnly.pre().isPresent() && !vOptOnly.build().isPresent()
                && "opt.1".equals(vOptOnly.optional().orElse(null)), "vOptOnly");
        check("21+-opt.1".equals(vOptOnly.toString()), "vOptOnly.toString()");

        Runtime.Version vSimple = Runtime.Version.parse("21");
        check(vSimple.feature() == 21 && vSimple.interim() == 0 && vSimple.update() == 0 && vSimple.patch() == 0, "vSimple");
        check(vSimple.pre().isEmpty() && vSimple.build().isEmpty() && vSimple.optional().isEmpty(), "vSimple opts");
        check(vSimple.equals(Runtime.Version.parse("21")), "vSimple equals");
        check(vSimple.hashCode() == Runtime.Version.parse("21").hashCode(), "vSimple hashCode");
        check(!vSimple.equals(Runtime.Version.parse("21.0.1")), "21 != 21.0.1");

        Runtime.Version vPreOpt = Runtime.Version.parse("21-ea-opt");
        check("ea".equals(vPreOpt.pre().orElse(null)) && vPreOpt.build().isEmpty()
                && "opt".equals(vPreOpt.optional().orElse(null)), "vPreOpt");
        Runtime.Version vBuild0 = Runtime.Version.parse("21-ea+0");
        check(Integer.valueOf(0).equals(vBuild0.build().orElse(null)), "vBuild0");

        Runtime.Version vPreNum9 = Runtime.Version.parse("21-9");
        Runtime.Version vPreNum10 = Runtime.Version.parse("21-10");
        Runtime.Version vPreEa = Runtime.Version.parse("21-ea");
        Runtime.Version vB1 = Runtime.Version.parse("21+1");
        Runtime.Version vB2 = Runtime.Version.parse("21+2");
        Runtime.Version vB2Opt = Runtime.Version.parse("21+2-foo");
        Runtime.Version v21_0_1 = Runtime.Version.parse("21.0.1");
        check(vPreNum9.compareTo(vPreNum10) < 0, "21-9 < 21-10");
        check(vPreNum10.compareTo(vPreEa) < 0, "21-10 < 21-ea");
        check(vPreEa.compareTo(vBuild0) < 0, "21-ea < 21-ea+0");
        check(vPreEa.compareTo(vSimple) < 0, "21-ea < 21");
        check(vSimple.compareTo(vB1) < 0, "21 < 21+1");
        check(vB1.compareTo(vB2) < 0, "21+1 < 21+2");
        check(vB2.compareTo(vB2Opt) < 0, "21+2 < 21+2-foo");
        check(vB2.compareToIgnoreOptional(vB2Opt) == 0, "compareToIgnoreOptional");
        check(vB2Opt.compareTo(v21_0_1) < 0, "21+2-foo < 21.0.1");

        for (String bad : new String[]{"", "0", "01", "21.0", "21.0.0", "21.01", "21-", "21+", "21-ea+-opt", "abc"}) {
            boolean threw = false;
            try { Runtime.Version.parse(bad); } catch (IllegalArgumentException e) { threw = true; }
            check(threw, "expected IAE for version: '" + bad + "'");
        }
        boolean npe = false;
        try { Runtime.Version.parse(null); } catch (NullPointerException e) { npe = true; }
        check(npe, "expected NPE for null version");

        for (String ovf : new String[]{"9999999999", "21+9999999999"}) {
            boolean nfe = false;
            try { Runtime.Version.parse(ovf); } catch (NumberFormatException e) { nfe = true; }
            check(nfe, "expected NFE for overflow version: " + ovf);
        }

        boolean uoe = false;
        try { v.version().add(99); } catch (UnsupportedOperationException e) { uoe = true; }
        check(uoe, "expected UOE for mutating Runtime.Version.version()");
    }

    public static void main(String[] args) throws Exception {
        testLocalDateTime();
        testDuration();
        testJarAndZip();
        testNioAndPaths();
        testBreakIteratorAndMisc();
        testRuntimeVersion();
        System.out.println("TURBINE_STDLIB_OK");
    }
}
