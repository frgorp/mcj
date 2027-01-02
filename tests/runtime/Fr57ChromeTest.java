import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.lang.reflect.Field;
import java.nio.ByteBuffer;
import java.nio.channels.Channel;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.InvalidAlgorithmParameterException;
import java.security.KeyPair;
import java.security.KeyPairGenerator;
import java.security.NoSuchAlgorithmException;
import java.security.PrivateKey;
import java.security.PublicKey;
import java.security.SecureRandom;
import java.security.Security;
import java.security.Signature;
import java.text.DecimalFormatSymbols;
import java.util.Arrays;
import java.util.Locale;
import java.util.Random;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executor;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

public final class Fr57ChromeTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static final class Holder {
        boolean flag;
        static boolean staticFlag;
        int num;
    }

    private static void testFileOutputStreamChannel() throws Exception {
        File tmp = File.createTempFile("mcj-fos-ch-", ".bin");
        tmp.deleteOnExit();
        try {
            FileOutputStream fos = new FileOutputStream(tmp);
            fos.write("hello ".getBytes(StandardCharsets.UTF_8));
            FileChannel ch = fos.getChannel();
            check(ch != null && ((Channel) ch).isOpen(), "channel open");
            check(fos.getChannel() == ch, "getChannel returns same instance");
            check(ch.position() == 6L, "channel position reflects fos write");
            ByteBuffer bb = ByteBuffer.wrap("world!".getBytes(StandardCharsets.UTF_8));
            while (bb.hasRemaining()) ch.write(bb);
            check(ch.position() == 12L && ch.size() == 12L, "channel pos/size after write");
            fos.write('?');
            check(ch.size() == 13L, "fos write after channel write");
            ch.truncate(12L);
            check(ch.size() == 12L && ch.position() == 12L, "channel truncate");
            fos.close();
            check(!((Channel) ch).isOpen(), "fos.close closes channel");
            check(!((Channel) fos.getChannel()).isOpen(), "getChannel after close is closed");
            byte[] got = Files.readAllBytes(tmp.toPath());
            check("hello world!".equals(new String(got, StandardCharsets.UTF_8)), "fos+channel contents");

            // Closing channel closes owning stream; append mode starts at EOF.
            FileOutputStream fos2 = new FileOutputStream(tmp, true);
            FileChannel ch2 = fos2.getChannel();
            check(ch2.position() == 12L, "append channel starts at EOF");
            fos2.write("++".getBytes(StandardCharsets.UTF_8));
            ((Channel) ch2).close();
            boolean threw = false;
            try { fos2.write('x'); } catch (IOException e) { threw = true; }
            check(threw, "write after channel.close throws IOE");
            check("hello world!++".equals(new String(Files.readAllBytes(tmp.toPath()), StandardCharsets.UTF_8)), "append contents");
        } finally {
            tmp.delete();
        }
    }

    private static void testSecurityProperty() {
        String key = "mcj.test.security.prop";
        check(Security.getProperty(key) == null, "missing property is null");
        Security.setProperty(key, "alpha");
        check("alpha".equals(Security.getProperty(key)), "set/get property");
        Security.setProperty(key, "beta");
        check("beta".equals(Security.getProperty(key)), "overwrite property");
        String ksType = Security.getProperty("keystore.type");
        check(ksType != null && !ksType.isEmpty(), "keystore.type present");
        boolean threw = false;
        try { Security.getProperty(null); } catch (NullPointerException e) { threw = true; }
        check(threw, "getProperty(null) NPE");
        threw = false;
        try { Security.setProperty(null, "v"); } catch (NullPointerException e) { threw = true; }
        check(threw, "setProperty(null, v) NPE");
        threw = false;
        try { Security.setProperty(key, null); } catch (NullPointerException e) { threw = true; }
        check(threw, "setProperty(k, null) NPE");
    }

    private static void testStringChars() {
        check("".chars().toArray().length == 0, "empty chars");
        int[] ascii = "Ab1".chars().toArray();
        check(Arrays.equals(ascii, new int[] { 65, 98, 49 }), "ascii chars");
        int[] bmp = "a\u00E9\u20AC".chars().toArray();
        check(Arrays.equals(bmp, new int[] { 0x61, 0xE9, 0x20AC }), "bmp chars");
        String sur = "\uD83D\uDE00";
        int[] units = sur.chars().toArray();
        check(Arrays.equals(units, new int[] { 0xD83D, 0xDE00 }), "surrogate UTF-16 code units");
    }

    private static void testFieldSetBoolean() throws Exception {
        Holder h = new Holder();
        Field f = Holder.class.getDeclaredField("flag");
        f.setBoolean(h, true);
        check(h.flag, "instance setBoolean true");
        check(Boolean.TRUE.equals(f.get(h)), "instance get boxed true");
        f.setBoolean(h, false);
        check(!h.flag, "instance setBoolean false");

        Field sf = Holder.class.getDeclaredField("staticFlag");
        sf.setBoolean(null, true);
        check(Holder.staticFlag, "static setBoolean true");
        sf.setBoolean(null, false);
        check(!Holder.staticFlag, "static setBoolean false");

        boolean threw = false;
        try { f.setBoolean(null, true); } catch (NullPointerException e) { threw = true; }
        check(threw, "setBoolean null receiver NPE");
        threw = false;
        try { f.setBoolean("wrong", true); } catch (IllegalArgumentException e) { threw = true; }
        check(threw, "setBoolean wrong receiver IAE");
        Field nf = Holder.class.getDeclaredField("num");
        threw = false;
        try { nf.setBoolean(h, true); } catch (IllegalArgumentException e) { threw = true; }
        check(threw, "setBoolean on int field IAE");
    }

    private static void testDecimalFormatSymbols() {
        DecimalFormatSymbols us = DecimalFormatSymbols.getInstance(Locale.US);
        check(us.getDecimalSeparator() == '.', "US decimal");
        check(us.getGroupingSeparator() == ',', "US grouping");
        check(us.getZeroDigit() == '0', "US zero");
        check(us.getMinusSign() == '-', "US minus");
        check(us.getPercent() == '%', "US percent");
        check(us.getPerMill() == '\u2030', "US perMill");
        check(us.getDigit() == '#', "US digit");
        check(us.getPatternSeparator() == ';', "US patternSep");
        check(us.getMonetaryDecimalSeparator() == '.', "US monDec");
        check(us.getMonetaryGroupingSeparator() == ',', "US monGrp");
        check("$".equals(us.getCurrencySymbol()), "US currency");
        check("USD".equals(us.getInternationalCurrencySymbol()), "US intlCurrency");
        check("NaN".equals(us.getNaN()), "US NaN");
        check("\u221E".equals(us.getInfinity()), "US infinity");
        check("E".equals(us.getExponentSeparator()), "US expSep");
        check(DecimalFormatSymbols.getAvailableLocales().length > 0, "DFS available locales");

        Locale deLoc = new Locale.Builder().setLanguage("de").setRegion("DE").build();
        DecimalFormatSymbols de = new DecimalFormatSymbols(deLoc);
        check(de.getDecimalSeparator() == ',' && de.getGroupingSeparator() == '.', "DE separators");
        check("EUR".equals(de.getInternationalCurrencySymbol()), "DE EUR");

        Locale frLoc = new Locale.Builder().setLanguage("fr").setRegion("FR").build();
        DecimalFormatSymbols fr = DecimalFormatSymbols.getInstance(frLoc);
        check(fr.getDecimalSeparator() == ',', "FR decimal");
        check(fr.getGroupingSeparator() == '\u202F' || fr.getGroupingSeparator() == '\u00A0', "FR grouping");

        DecimalFormatSymbols root = DecimalFormatSymbols.getInstance(Locale.ROOT);
        check(root.getDecimalSeparator() == '.' && "XXX".equals(root.getInternationalCurrencySymbol()), "ROOT");

        DecimalFormatSymbols copy = (DecimalFormatSymbols) us.clone();
        check(copy != us && copy.equals(us) && copy.hashCode() == us.hashCode(), "DFS clone/equals/hashCode");
        copy.setDecimalSeparator('_');
        copy.setGroupingSeparator(' ');
        copy.setExponentSeparator("e");
        copy.setNaN("NAN");
        copy.setInfinity("INF");
        copy.setCurrencySymbol("C");
        copy.setInternationalCurrencySymbol("CCC");
        check(copy.getDecimalSeparator() == '_' && us.getDecimalSeparator() == '.', "DFS mutators isolated");
        check("e".equals(copy.getExponentSeparator()) && "NAN".equals(copy.getNaN()) && "INF".equals(copy.getInfinity()), "DFS string mutators");
        check(!copy.equals(us), "DFS inequality after mutate");

        boolean threw = false;
        try { new DecimalFormatSymbols(null); } catch (NullPointerException e) { threw = true; }
        check(threw, "DFS(null) NPE");
        threw = false;
        try { DecimalFormatSymbols.getInstance(null); } catch (NullPointerException e) { threw = true; }
        check(threw, "DFS.getInstance(null) NPE");
        threw = false;
        try { copy.setExponentSeparator(null); } catch (NullPointerException e) { threw = true; }
        check(threw, "DFS.setExponentSeparator(null) NPE");
    }

    private static void testSecureRandom() throws Exception {
        SecureRandom sr = new SecureRandom();
        check(sr instanceof Random, "SecureRandom extends Random");
        check(sr.getAlgorithm() != null && !sr.getAlgorithm().isEmpty(), "SR algorithm");
        byte[] a = new byte[32];
        byte[] b = new byte[32];
        sr.nextBytes(a);
        sr.nextBytes(b);
        check(!Arrays.equals(a, b), "two 32-byte draws differ");

        sr.nextBytes(new byte[0]);
        sr.setSeed(new byte[] { 1, 2, 3 });
        sr.setSeed(12345L);
        byte[] seed = sr.generateSeed(16);
        byte[] gseed = SecureRandom.getSeed(16);
        check(seed.length == 16 && gseed.length == 16 && !Arrays.equals(seed, gseed), "seeds");

        Random r = sr;
        int v = r.nextInt(100);
        check(v >= 0 && v < 100, "Random.nextInt(bound) via SecureRandom");
        double d = r.nextDouble();
        check(d >= 0.0 && d < 1.0, "Random.nextDouble via SecureRandom");

        SecureRandom sr2 = new SecureRandom(new byte[] { 9, 8, 7 });
        byte[] c = new byte[16];
        sr2.nextBytes(c);
        check(c.length == 16, "SR(byte[])");

        SecureRandom drbg = SecureRandom.getInstance("DRBG");
        check("DRBG".equals(drbg.getAlgorithm()), "getInstance DRBG");
        SecureRandom strong = SecureRandom.getInstanceStrong();
        check(strong != null, "getInstanceStrong");

        boolean threw = false;
        try { SecureRandom.getInstance("NO_SUCH_PRNG_999"); } catch (NoSuchAlgorithmException e) { threw = true; }
        check(threw, "SR unknown alg NSAE");
        threw = false;
        try { sr.nextBytes(null); } catch (NullPointerException e) { threw = true; }
        check(threw, "SR nextBytes(null) NPE");
        threw = false;
        try { sr.generateSeed(-1); } catch (IllegalArgumentException e) { threw = true; }
        check(threw, "SR generateSeed(-1) IAE");

        // User subclass allocates McjRandom (not McjSecureRandomObj); must not OOB-read alg.
        class SubSecureRandom extends SecureRandom {
            final int sentinel = 0x13572468;
            SubSecureRandom() { super(); }
        }
        SubSecureRandom ssr = new SubSecureRandom();
        ssr.setSeed(new byte[] { 4, 5 });
        ssr.setSeed(99L);
        check(ssr.getAlgorithm() != null && !ssr.getAlgorithm().isEmpty(), "SR subclass getAlgorithm");
        byte[] sb = new byte[8];
        ssr.nextBytes(sb);
        check(ssr.sentinel == 0x13572468, "SR subclass sentinel intact");
    }

    private static void testKeyPairGenerator() throws Exception {
        byte[] msg = "sign-this-payload".getBytes(StandardCharsets.UTF_8);

        KeyPairGenerator ecKpg = KeyPairGenerator.getInstance("EC");
        check("EC".equals(ecKpg.getAlgorithm()), "EC alg");
        ecKpg.initialize(256);
        KeyPair ecKp = ecKpg.generateKeyPair();
        PublicKey ecPub = ecKp.getPublic();
        PrivateKey ecPriv = ecKp.getPrivate();
        check(ecPub != null && ecPriv != null, "EC keys non-null");
        check("EC".equals(ecPub.getAlgorithm()) && "X.509".equals(ecPub.getFormat()), "EC pub meta");
        check("EC".equals(ecPriv.getAlgorithm()) && "PKCS#8".equals(ecPriv.getFormat()), "EC priv meta");
        check(ecPub.getEncoded().length > 0 && ecPriv.getEncoded().length > 0, "EC encoded non-empty");

        Signature sig = Signature.getInstance("SHA256withECDSA");
        sig.initSign(ecPriv);
        sig.update(msg);
        byte[] sigBytes = sig.sign();
        sig.initVerify(ecPub);
        sig.update(msg);
        check(sig.verify(sigBytes), "ECDSA sign/verify");

        KeyPairGenerator edKpg = KeyPairGenerator.getInstance("Ed25519");
        KeyPair edKp = edKpg.genKeyPair();
        check(edKp.getPublic() != null && edKp.getPrivate() != null, "Ed25519 keys");

        KeyPairGenerator rsaKpg = KeyPairGenerator.getInstance("RSA");
        rsaKpg.initialize(2048, new SecureRandom());
        KeyPair rsaKp = rsaKpg.generateKeyPair();
        check("RSA".equals(rsaKp.getPublic().getAlgorithm()) && rsaKp.getPublic().getEncoded().length > 200, "RSA pub");
        Signature rsig = Signature.getInstance("SHA256withRSA");
        rsig.initSign(rsaKp.getPrivate());
        rsig.update(msg);
        byte[] rbytes = rsig.sign();
        rsig.initVerify(rsaKp.getPublic());
        rsig.update(msg);
        check(rsig.verify(rbytes), "RSA sign/verify");

        KeyPair manual = new KeyPair(ecPub, ecPriv);
        check(manual.getPublic() == ecPub && manual.getPrivate() == ecPriv, "KeyPair ctor/getters");

        boolean threw = false;
        try { KeyPairGenerator.getInstance("NO_SUCH_KPG"); } catch (NoSuchAlgorithmException e) { threw = true; }
        check(threw, "KPG unknown alg NSAE");
        threw = false;
        try { ecKpg.initialize(123); } catch (IllegalArgumentException e) { threw = true; }
        check(threw, "EC bad keysize IAE");
        threw = false;
        try { ecKpg.initialize((java.security.spec.AlgorithmParameterSpec) null); } catch (InvalidAlgorithmParameterException e) { threw = true; }
        check(threw, "KPG null APS IAPE");

        // User subclass allocates McjObj + user fields (not McjKeyPairGeneratorObj); must not corrupt fields.
        class SubKpg extends KeyPairGenerator {
            int sentinel = 0x24681357;
            SubKpg(String alg) { super(alg); }
            @Override public void initialize(int keysize, SecureRandom random) {}
            @Override public KeyPair generateKeyPair() { return null; }
        }
        SubKpg sk = new SubKpg("RSA");
        check(sk.sentinel == 0x24681357, "KPG subclass sentinel intact after super(alg)");
        check(sk.getAlgorithm() != null, "KPG subclass getAlgorithm");
        check(sk.generateKeyPair() == null && sk.sentinel == 0x24681357, "KPG subclass override");
    }

    private static void testExecutorInterface() throws Exception {
        ExecutorService pool = Executors.newSingleThreadExecutor();
        check(pool instanceof Executor, "ExecutorService instanceof Executor");
        Executor asExec = pool;
        final CountDownLatch latch = new CountDownLatch(2);
        final AtomicInteger hits = new AtomicInteger();
        Runnable r = new Runnable() {
            @Override public void run() { hits.incrementAndGet(); latch.countDown(); }
        };
        asExec.execute(r);
        pool.execute(r);
        check(latch.await(5, TimeUnit.SECONDS) && hits.get() == 2, "Executor.execute on pool");
        pool.shutdown();
        check(pool.awaitTermination(5, TimeUnit.SECONDS), "pool terminated");

        final AtomicInteger customHits = new AtomicInteger();
        Executor custom = new Executor() {
            @Override public void execute(Runnable command) { customHits.incrementAndGet(); command.run(); }
        };
        custom.execute(new Runnable() { @Override public void run() { customHits.addAndGet(10); } });
        check(customHits.get() == 11, "custom Executor.execute");
    }

    public static void main(String[] args) throws Exception {
        testFileOutputStreamChannel();
        testSecurityProperty();
        testStringChars();
        testFieldSetBoolean();
        testDecimalFormatSymbols();
        testSecureRandom();
        testKeyPairGenerator();
        testExecutorInterface();
        System.out.println("FR57_CHROME_OK");
    }
}
