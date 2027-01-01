import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.StringReader;
import java.lang.invoke.MethodHandles;
import java.net.InetAddress;
import java.net.URI;
import java.net.UnknownHostException;
import java.nio.CharBuffer;
import java.nio.charset.StandardCharsets;
import java.nio.file.FileSystem;
import java.nio.file.FileSystems;
import java.nio.file.FileVisitOption;
import java.nio.file.FileVisitResult;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.SimpleFileVisitor;
import java.nio.file.attribute.BasicFileAttributes;
import java.util.AbstractQueue;
import java.util.ArrayList;
import java.util.EnumSet;
import java.util.Enumeration;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.LinkedHashSet;
import java.util.ListResourceBundle;
import java.util.Locale;
import java.util.Map;
import java.util.MissingResourceException;
import java.util.NoSuchElementException;
import java.util.PropertyResourceBundle;
import java.util.ResourceBundle;
import java.util.Set;
import java.util.TimeZone;
import java.lang.module.ModuleFinder;
import java.util.stream.Stream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

public class JdkStubsTest {
    public static final class SampleBundle extends ListResourceBundle {
        @Override
        protected Object[][] getContents() {
            return new Object[][] {
                { "greeting", "hello" },
                { "count", Integer.valueOf(42) }
            };
        }
    }

    public static final class SampleBundle_fr extends ListResourceBundle {
        @Override
        protected Object[][] getContents() {
            return new Object[][] {
                { "greeting", "bonjour" }
            };
        }
    }

    enum Color { RED, GREEN, BLUE, YELLOW, PURPLE }

    static final class MiniQueue extends AbstractQueue<String> {
        private final ArrayList<String> items = new ArrayList<>();
        @Override public Iterator<String> iterator() { return items.iterator(); }
        @Override public int size() { return items.size(); }
        @Override public boolean offer(String s) { return items.add(s); }
        @Override public String poll() { return items.isEmpty() ? null : items.remove(0); }
        @Override public String peek() { return items.isEmpty() ? null : items.get(0); }
    }

    static final class SubMre extends MissingResourceException {
        SubMre(String s, String c, String k) { super(s, c, k); }
    }

    static final class SubTz extends TimeZone {
        @Override public int getOffset(int era, int y, int m, int d, int dow, int ms) { return 0; }
        @Override public void setRawOffset(int off) {}
        @Override public int getRawOffset() { return 0; }
        @Override public boolean useDaylightTime() { return false; }
        @Override public boolean inDaylightTime(java.util.Date date) { return false; }
    }

    static final class LazyInit {
        static boolean inited;
        static { inited = true; }
    }

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    @SuppressWarnings("deprecation")
    public static void main(String[] args) throws Exception {
        // 1. java.lang.Module
        Module m = JdkStubsTest.class.getModule();
        check(m != null, "module non-null");
        check(!m.isNamed(), "app module unnamed");
        check(m.getName() == null, "unnamed module getName null");
        check(m.canRead(m), "canRead self");
        check(m.addReads(m) == m, "addReads returns self");
        check(m.addExports("pkg", m) == m, "addExports returns self");
        check(m.addUses(Runnable.class) == m, "addUses returns self");
        check(m.isExported("pkg"), "unnamed exports all");
        check(m.isOpen("pkg"), "unnamed opens all");
        ClassLoader sys = ClassLoader.getSystemClassLoader();
        check(sys != null && sys.getUnnamedModule() != null, "unnamed module via CL");

        // 2. ResourceBundle / ListResourceBundle / PropertyResourceBundle
        ResourceBundle rb = ResourceBundle.getBundle(SampleBundle.class.getName(), Locale.ROOT);
        check("hello".equals(rb.getString("greeting")), "rb greeting");
        check(Integer.valueOf(42).equals(rb.getObject("count")), "rb count");
        check(rb.containsKey("greeting") && !rb.containsKey("missing"), "rb containsKey");
        check(rb.keySet().size() == 2, "rb keySet size");
        int kcnt = 0;
        for (Enumeration<String> e = rb.getKeys(); e.hasMoreElements(); ) {
            String k = e.nextElement();
            check(k.equals("greeting") || k.equals("count"), "rb key " + k);
            kcnt++;
        }
        check(kcnt == 2, "rb getKeys count");

        ResourceBundle rbFr = ResourceBundle.getBundle(SampleBundle.class.getName(), new Locale("fr"));
        check("bonjour".equals(rbFr.getString("greeting")), "rb fr greeting");

        // Direct PropertyResourceBundle (InputStream & Reader)
        PropertyResourceBundle prb = new PropertyResourceBundle(
            new ByteArrayInputStream("k1=v1\nk2=v2\n".getBytes(StandardCharsets.UTF_8)));
        check("v1".equals(prb.getString("k1")), "prb is k1");
        check("v2".equals(prb.getString("k2")), "prb is k2");
        PropertyResourceBundle prbR = new PropertyResourceBundle(new StringReader("rx=ok\n"));
        check("ok".equals(prbR.getString("rx")), "prb reader rx");

        // Embedded .properties bundle (when present in JAR)
        try (InputStream probe = JdkStubsTest.class.getClassLoader().getResourceAsStream("jdkstubs_test.properties")) {
            if (probe != null) {
                ResourceBundle erb = ResourceBundle.getBundle("jdkstubs_test", Locale.ROOT);
                check("embedded-ok".equals(erb.getString("msg")), "embedded props bundle");
            }
        }

        // MissingResourceException on missing bundle & missing key
        boolean threw = false;
        try {
            ResourceBundle.getBundle("no.such.BundleNameXYZ");
        } catch (MissingResourceException ex) {
            threw = true;
            check(ex.getClassName() != null && ex.getKey() != null, "mre fields");
        }
        check(threw, "missing bundle throws MRE");
        threw = false;
        try {
            rb.getString("nope");
        } catch (MissingResourceException ex) {
            threw = "nope".equals(ex.getKey());
        }
        check(threw, "missing key throws MRE");

        // 3. ModuleFinder
        ModuleFinder mf = ModuleFinder.of();
        check(mf.findAll().isEmpty(), "ModuleFinder.of() empty");
        check(mf.find("java.base").isEmpty(), "ModuleFinder.of().find empty");
        check(ModuleFinder.compose(mf).findAll().isEmpty(), "ModuleFinder.compose empty");

        // 4. TimeZone
        TimeZone utc = TimeZone.getTimeZone("UTC");
        check("UTC".equals(utc.getID()) && utc.getRawOffset() == 0, "tz UTC");
        check(utc.getOffset(0L) == 0 && utc.getDSTSavings() == 0 && !utc.useDaylightTime(), "tz UTC fields");
        TimeZone p5 = TimeZone.getTimeZone("GMT+05:30");
        check(p5.getRawOffset() == (5 * 3600 + 1800) * 1000, "tz GMT+05:30 offset");
        TimeZone m4 = TimeZone.getTimeZone("GMT-4");
        check(m4.getRawOffset() == -4 * 3600 * 1000, "tz GMT-4 offset");
        TimeZone unk = TimeZone.getTimeZone("Invalid/Zone_XYZ");
        check("GMT".equals(unk.getID()) && unk.getRawOffset() == 0, "tz unknown -> GMT");
        TimeZone saved = TimeZone.getDefault();
        try {
            TimeZone.setDefault(p5);
            check(TimeZone.getDefault().getRawOffset() == p5.getRawOffset(), "tz setDefault");
        } finally {
            TimeZone.setDefault(saved);
        }

        // 5. InetAddress
        InetAddress lo = InetAddress.getLoopbackAddress();
        check("127.0.0.1".equals(lo.getHostAddress()) && lo.isLoopbackAddress(), "loopback");
        byte[] loBytes = lo.getAddress();
        check(loBytes.length == 4 && loBytes[0] == 127 && loBytes[3] == 1, "loopback bytes");
        InetAddress ip = InetAddress.getByName("10.0.0.2");
        check("10.0.0.2".equals(ip.getHostAddress()) && !ip.isLoopbackAddress(), "ipv4 literal");
        InetAddress byAddr = InetAddress.getByAddress("h", new byte[] { 10, 0, 0, 2 });
        check(ip.equals(byAddr) && "h".equals(byAddr.getHostName()), "getByAddress");
        InetAddress any = InetAddress.getByAddress(new byte[] { 0, 0, 0, 0 });
        check(any.isAnyLocalAddress(), "anyLocal");
        threw = false;
        try {
            InetAddress.getByName("nonexistent.invalid");
        } catch (UnknownHostException ex) {
            threw = true;
        }
        check(threw, "unknown host throws UHE");

        // 6. Small collection / stream / locale / URI / NIO wrappers
        HashMap<String, Integer> hm = HashMap.newHashMap(8);
        hm.put("a", 1);
        check(hm.get("a") == 1, "HashMap.newHashMap");
        HashSet<String> hs = HashSet.newHashSet(8);
        hs.add("x");
        check(hs.contains("x"), "HashSet.newHashSet");
        Map<String, String> me = Map.ofEntries(Map.entry("k1", "v1"), Map.entry("k2", "v2"));
        check(me.size() == 2 && "v2".equals(me.get("k2")), "Map.ofEntries");
        Set<Color> es4 = EnumSet.of(Color.RED, Color.GREEN, Color.BLUE, Color.YELLOW);
        check(es4.size() == 4, "EnumSet.of(4)");
        Set<Color> es5 = EnumSet.of(Color.RED, Color.GREEN, Color.BLUE, Color.YELLOW, Color.PURPLE);
        check(es5.size() == 5, "EnumSet.of(5)");
        check("one".equals(Stream.of("one").findAny().orElse("")), "Stream.findAny");
        check(Locale.getDefault(Locale.Category.DISPLAY) != null, "Locale.getDefault(Category)");

        URI u = new URI("file:///tmp/a/b");
        check("///tmp/a/b".equals(u.getSchemeSpecificPart()), "URI.getSchemeSpecificPart");
        Path dir = Files.createTempDirectory("mcj-jdkstubs-");
        try {
            Path f1 = dir.resolve("a.txt");
            try (var bw = Files.newBufferedWriter(f1)) {
                bw.write("hi");
            }
            Path f2 = f1.resolveSibling("b.txt");
            check(f2.equals(dir.resolve("b.txt")), "Path.resolveSibling");
            check(Files.isSameFile(f1, Path.of(f1.toUri())), "Path.of(URI) & Files.isSameFile");
            Files.deleteIfExists(f1);
            // ZIP filesystem via FileSystems.newFileSystem(Path, ClassLoader)
            Path zpath = dir.resolve("sample.zip");
            try (ZipOutputStream zos = new ZipOutputStream(Files.newOutputStream(zpath))) {
                zos.putNextEntry(new ZipEntry("sub/hello.txt"));
                zos.write("zip-ok".getBytes(StandardCharsets.UTF_8));
                zos.closeEntry();
            }
            try (FileSystem zfs = FileSystems.newFileSystem(zpath, (ClassLoader) null)) {
                Path zp = zfs.getPath("/sub/hello.txt");
                check(Files.exists(zp) && Files.isRegularFile(zp), "zipfs exists");
                check("zip-ok".equals(Files.readString(zp)), "zipfs readString");
                check(Files.isDirectory(zfs.getPath("/sub")), "zipfs isDir");
                check(Files.notExists(zfs.getPath("/missing")), "zipfs notExists");
            }
            Files.deleteIfExists(zpath);
        } finally {
            Files.deleteIfExists(dir);
        }

        // 7. AbstractQueue subclass, Set.of(8/9), Stream.reduce, EnumSet.clone, CharBuffer, readNBytes, enums
        MiniQueue mq = new MiniQueue();
        check(mq.add("a") && mq.add("b") && mq.size() == 2, "AbstractQueue.add");
        check("a".equals(mq.element()) && "a".equals(mq.remove()) && "b".equals(mq.peek()), "AbstractQueue.element/remove");
        mq.clear();
        check(mq.isEmpty(), "AbstractQueue.clear");
        threw = false;
        try { mq.remove(); } catch (NoSuchElementException ex) { threw = true; }
        check(threw, "AbstractQueue.remove empty");

        check(Set.of(1, 2, 3, 4, 5, 6, 7, 8).size() == 8, "Set.of(8)");
        check(Set.of(1, 2, 3, 4, 5, 6, 7, 8, 9).size() == 9, "Set.of(9)");
        check("abc".equals(Stream.of("a", "b", "c").reduce((x, y) -> x + y).orElse("")), "Stream.reduce");
        EnumSet<Color> esClone = EnumSet.of(Color.RED, Color.BLUE).clone();
        check(esClone.size() == 2 && esClone.contains(Color.BLUE), "EnumSet.clone");
        LinkedHashSet<String> lhs = new LinkedHashSet<>(4, 0.75f);
        lhs.add("z");
        check(lhs.contains("z"), "LinkedHashSet(int,float)");
        check(FileVisitOption.FOLLOW_LINKS.name().equals("FOLLOW_LINKS"), "FileVisitOption.FOLLOW_LINKS");
        check(LinkOption.NOFOLLOW_LINKS.name().equals("NOFOLLOW_LINKS"), "LinkOption.NOFOLLOW_LINKS");
        check(Locale.forLanguageTag("en-US").getLanguage().equals("en"), "Locale.forLanguageTag");
        check(Locale.ROOT.getUnicodeLocaleType("tz") == null && !Locale.ROOT.hasExtensions(), "Locale unicode/ext");

        CharBuffer cb = CharBuffer.allocate(8);
        cb.put("abcd");
        cb.flip();
        cb.get();
        cb.compact();
        cb.put(CharBuffer.wrap("ef"));
        cb.flip();
        check("bcdef".equals(cb.toString()), "CharBuffer compact/put");

        byte[] rnb = new byte[5];
        int got = new ByteArrayInputStream("hello world".getBytes(StandardCharsets.UTF_8)).readNBytes(rnb, 1, 3);
        check(got == 3 && new String(rnb, 1, 3, StandardCharsets.UTF_8).equals("hel"), "InputStream.readNBytes");

        // 8. Audit regressions: unmodifiable keySet, MRE subclass, URI colon, readNBytes NPE,
        // overlapping CharBuffer.put, TimeZone.clone, non-existent isSameFile, bad jar URI,
        // Lookup.ensureInitialized, walkFileTree symlink/cycle/exception/SKIP_SIBLINGS.
        try { rb.keySet().clear(); } catch (UnsupportedOperationException expected) {}
        check("hello".equals(rb.getString("greeting")) && rb.keySet().size() == 2, "rb keySet isolated");
        try { prb.keySet().remove("k1"); } catch (UnsupportedOperationException expected) {}
        check("v1".equals(prb.getString("k1")) && prb.keySet().size() == 2, "prb keySet isolated");

        ResourceBundle.clearCache();
        ResourceBundle rb2 = ResourceBundle.getBundle(SampleBundle.class.getName(), Locale.ROOT);
        check("hello".equals(rb2.getString("greeting")), "rb reload after clearCache");

        SubMre smre = new SubMre("msg", "cls", "key");
        check("msg".equals(smre.getMessage()), "SubMre message");
        check(smre.getClassName() == null || "cls".equals(smre.getClassName()), "SubMre className safe");
        check(smre.getKey() == null || "key".equals(smre.getKey()), "SubMre key safe");

        TimeZone utcClone = (TimeZone) utc.clone();
        check("UTC".equals(utcClone.getID()) && utcClone.getRawOffset() == 0, "TimeZone.clone");
        SubTz stz = new SubTz();
        try {
            TimeZone.setDefault(stz);
            TimeZone.setDefault(saved);
        } catch (UnsupportedOperationException expected) {
        }

        URI relColon = new URI("foo/bar:baz");
        check(!relColon.isAbsolute() && "foo/bar:baz".equals(relColon.getSchemeSpecificPart()), "URI foo/bar:baz");
        URI absPathColon = new URI("/a:b");
        check(!absPathColon.isAbsolute() && "/a:b".equals(absPathColon.getSchemeSpecificPart()), "URI /a:b");
        URI qColon = new URI("a?x:y#frag");
        check(!qColon.isAbsolute() && "a?x:y".equals(qColon.getSchemeSpecificPart()), "URI a?x:y#frag");
        check(new URI("file:///x").isAbsolute(), "URI file absolute");

        threw = false;
        try {
            InputStream nil = null;
            nil.readNBytes(rnb, 0, 0);
        } catch (NullPointerException ex) {
            threw = true;
        }
        check(threw, "readNBytes null receiver NPE");

        char[] backing = "abcdef".toCharArray();
        CharBuffer srcCb = CharBuffer.wrap(backing, 0, 4);
        CharBuffer dstCb = CharBuffer.wrap(backing, 1, 5);
        dstCb.put(srcCb);
        check("aabcdf".equals(new String(backing)), "CharBuffer overlapping put: " + new String(backing));

        MethodHandles.lookup().ensureInitialized(LazyInit.class);
        check(LazyInit.inited, "Lookup.ensureInitialized");

        threw = false;
        try {
            FileSystems.newFileSystem(URI.create("jar:http://example.invalid/a.jar!/"), Map.of());
        } catch (IllegalArgumentException | java.nio.file.FileSystemNotFoundException ex) {
            threw = true;
        }
        check(threw, "unsupported jar URI throws IAE/FSNFE");

        Path wdir = Files.createTempDirectory("mcj-walk-");
        try {
            Path missing = wdir.resolve("does-not-exist");
            check(Files.isSameFile(missing, wdir.resolve("does-not-exist")), "isSameFile equal nonexistent");

            Path realDir = Files.createDirectories(wdir.resolve("real"));
            Path realFile = realDir.resolve("f.txt");
            Files.writeString(realFile, "x");
            Path linkDir = Files.createSymbolicLink(wdir.resolve("linkdir"), realDir);
            Path brokenLink = Files.createSymbolicLink(wdir.resolve("broken"), wdir.resolve("nope"));
            Path loopDir = Files.createDirectories(wdir.resolve("loop"));
            Path loopLink = Files.createSymbolicLink(loopDir.resolve("back"), loopDir);
            Path sibDir = Files.createDirectories(wdir.resolve("sibs"));
            Path s1 = Files.createDirectories(sibDir.resolve("d1"));
            Path s2 = Files.createDirectories(sibDir.resolve("d2"));

            // Default walk (no FOLLOW_LINKS): symlink dir not entered, broken link visited via visitFile.
            int[] counts = new int[3]; // [realFileVisits, linkDirAsFile, brokenAsFile]
            Files.walkFileTree(wdir, Set.of(), 10, new SimpleFileVisitor<Path>() {
                @Override
                public FileVisitResult visitFile(Path file, BasicFileAttributes attrs) {
                    if (file.getFileName().toString().equals("f.txt")) counts[0]++;
                    if (file.equals(linkDir) && attrs.isSymbolicLink() && !attrs.isDirectory()) counts[1]++;
                    if (file.equals(brokenLink) && attrs.isSymbolicLink() && !attrs.isDirectory()) counts[2]++;
                    return FileVisitResult.CONTINUE;
                }
            });
            check(counts[0] == 1, "walk default visits f.txt once, got " + counts[0]);
            check(counts[1] == 1, "walk default visits linkdir as file");
            check(counts[2] == 1, "walk default visits broken symlink as file");

            // FOLLOW_LINKS on cycle: visitFileFailed called with IOException (no stack overflow).
            int[] failed = new int[1];
            Files.walkFileTree(loopDir, Set.of(FileVisitOption.FOLLOW_LINKS), 20, new SimpleFileVisitor<Path>() {
                @Override
                public FileVisitResult visitFileFailed(Path file, IOException exc) {
                    if (file.equals(loopLink) && exc != null) failed[0]++;
                    return FileVisitResult.CONTINUE;
                }
            });
            check(failed[0] == 1, "walk FOLLOW_LINKS detects symlink loop");

            // RuntimeException and IOException from visitFile propagate without postVisitDirectory.
            int[] postCalled = new int[1];
            threw = false;
            try {
                Files.walkFileTree(realDir, Set.of(), 5, new SimpleFileVisitor<Path>() {
                    @Override
                    public FileVisitResult visitFile(Path file, BasicFileAttributes attrs) {
                        throw new IllegalStateException("boom");
                    }
                    @Override
                    public FileVisitResult postVisitDirectory(Path d, IOException exc) {
                        postCalled[0]++;
                        return FileVisitResult.CONTINUE;
                    }
                });
            } catch (IllegalStateException ex) {
                threw = "boom".equals(ex.getMessage());
            }
            check(threw && postCalled[0] == 0, "walk propagates RuntimeException without postVisitDirectory");

            threw = false;
            try {
                Files.walkFileTree(realDir, Set.of(), 5, new SimpleFileVisitor<Path>() {
                    @Override
                    public FileVisitResult visitFile(Path file, BasicFileAttributes attrs) throws IOException {
                        throw new IOException("io-boom");
                    }
                    @Override
                    public FileVisitResult postVisitDirectory(Path d, IOException exc) {
                        postCalled[0]++;
                        return FileVisitResult.CONTINUE;
                    }
                });
            } catch (IOException ex) {
                threw = "io-boom".equals(ex.getMessage());
            }
            check(threw && postCalled[0] == 0, "walk propagates IOException without postVisitDirectory");

            // SKIP_SIBLINGS from postVisitDirectory acts as CONTINUE (OpenJDK Files.walkFileTree),
            // while SKIP_SIBLINGS from preVisitDirectory skips remaining sibling directories.
            int[] postSibVisited = new int[1];
            Files.walkFileTree(sibDir, Set.of(), 5, new SimpleFileVisitor<Path>() {
                @Override
                public FileVisitResult preVisitDirectory(Path d, BasicFileAttributes attrs) {
                    if (d.equals(s1) || d.equals(s2)) postSibVisited[0]++;
                    return FileVisitResult.CONTINUE;
                }
                @Override
                public FileVisitResult postVisitDirectory(Path d, IOException exc) {
                    if (d.equals(s1) || d.equals(s2)) return FileVisitResult.SKIP_SIBLINGS;
                    return FileVisitResult.CONTINUE;
                }
            });
            check(postSibVisited[0] == 2, "walk SKIP_SIBLINGS from postVisitDirectory -> CONTINUE, got " + postSibVisited[0]);

            int[] preSibVisited = new int[1];
            Files.walkFileTree(sibDir, Set.of(), 5, new SimpleFileVisitor<Path>() {
                @Override
                public FileVisitResult preVisitDirectory(Path d, BasicFileAttributes attrs) {
                    if (d.equals(s1) || d.equals(s2)) {
                        preSibVisited[0]++;
                        return FileVisitResult.SKIP_SIBLINGS;
                    }
                    return FileVisitResult.CONTINUE;
                }
            });
            check(preSibVisited[0] == 1, "walk SKIP_SIBLINGS from preVisitDirectory, got " + preSibVisited[0]);
        } finally {
            for (String rel : new String[] { "real/f.txt", "real", "linkdir", "broken",
                                             "loop/back", "loop", "sibs/d1", "sibs/d2", "sibs" }) {
                Files.deleteIfExists(wdir.resolve(rel));
            }
            Files.deleteIfExists(wdir);
        }

        // Force GC across cached/pinned singletons
        for (int i = 0; i < 8; i++) System.gc();
        check("hello".equals(ResourceBundle.getBundle(SampleBundle.class.getName(), Locale.ROOT).getString("greeting")),
              "rb survives gc");

        System.out.println("JDK_STUBS_OK");
    }
}
