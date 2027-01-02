import java.util.Locale;
import java.util.concurrent.Callable;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.RejectedExecutionHandler;
import java.util.concurrent.ThreadFactory;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicIntegerFieldUpdater;
import java.util.concurrent.atomic.AtomicLongFieldUpdater;
import java.util.concurrent.atomic.AtomicReferenceFieldUpdater;

public final class Fr57ExtrasTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static final class CustomNumber extends Number {
        private final long val;
        CustomNumber(long v) { super(); this.val = v; }
        @Override public int intValue() { return (int) val; }
        @Override public long longValue() { return val; }
        @Override public float floatValue() { return (float) val; }
        @Override public double doubleValue() { return (double) val; }
    }

    private static final class Node {
        volatile int iv;
        volatile long lv;
        volatile String rv;
        int plainInt;
        static volatile int staticInt;
    }

    private static final AtomicIntegerFieldUpdater<Node> IV_UPD =
            AtomicIntegerFieldUpdater.newUpdater(Node.class, "iv");
    private static final AtomicLongFieldUpdater<Node> LV_UPD =
            AtomicLongFieldUpdater.newUpdater(Node.class, "lv");
    private static final AtomicReferenceFieldUpdater<Node, String> RV_UPD =
            AtomicReferenceFieldUpdater.newUpdater(Node.class, String.class, "rv");

    private static void testNumberSubclass() {
        Number n = new CustomNumber(0x000000010000002AL);
        check(n.longValue() == 0x000000010000002AL, "Number.longValue");
        check(n.intValue() == 42, "Number.intValue");
        check(n.shortValue() == 42, "Number.shortValue");
        check(n.byteValue() == 42, "Number.byteValue");
        check(n.doubleValue() == (double) 0x000000010000002AL, "Number.doubleValue");
        check(n.floatValue() == (float) 0x000000010000002AL, "Number.floatValue");
    }

    private static void testStringBuilderInsert() {
        StringBuilder sb = new StringBuilder("ace");
        sb.insert(1, new char[] { 'x', 'b', 'y' }, 1, 1);
        check("abce".equals(sb.toString()), "insert char[] slice");
        sb.insert(3, (CharSequence) "zzdww", 2, 3);
        check("abcde".equals(sb.toString()), "insert CharSequence slice");
        sb.insert(5, (CharSequence) null, 1, 3);
        check("abcdeul".equals(sb.toString()), "insert null CharSequence");
        sb.insert(0, sb, 0, 2);
        check("ababcdeul".equals(sb.toString()), "insert self CharSequence");

        boolean threw = false;
        try { sb.insert(-1, "x", 0, 1); } catch (IndexOutOfBoundsException e) { threw = true; }
        check(threw, "insert CS neg dst");
        threw = false;
        try { sb.insert(0, "ab", 1, 3); } catch (IndexOutOfBoundsException e) { threw = true; }
        check(threw, "insert CS end > len");
        threw = false;
        try { sb.insert(0, new char[] { 'a' }, 0, 2); } catch (IndexOutOfBoundsException e) { threw = true; }
        check(threw, "insert char[] len overflow");
        threw = false;
        try { sb.insert(0, new char[] { 'a', 'b' }, 1, Integer.MAX_VALUE); } catch (IndexOutOfBoundsException e) { threw = true; }
        check(threw, "insert char[] int overflow");

        final StringBuilder shrinkSb = new StringBuilder("abcd");
        CharSequence shrinker = new CharSequence() {
            private boolean shrunk;
            private void shrink() {
                if (!shrunk) {
                    shrunk = true;
                    shrinkSb.setLength(0);
                }
            }
            @Override public int length() { shrink(); return 2; }
            @Override public char charAt(int i) { shrink(); return 'x'; }
            @Override public CharSequence subSequence(int s, int e) { return "xx".substring(s, e); }
            @Override public String toString() { shrink(); return "xx"; }
        };
        threw = false;
        try { shrinkSb.insert(3, shrinker, 0, 1); } catch (IndexOutOfBoundsException e) { threw = true; }
        check(threw, "insert CS shrinking sb throws IOOBE");
    }

    private static void testLocaleAndBuilder() {
        Locale[] avail = Locale.getAvailableLocales();
        check(avail != null && avail.length > 0, "getAvailableLocales non-empty");
        boolean foundUs = false;
        for (Locale l : avail) {
            if (Locale.US.equals(l)) { foundUs = true; break; }
        }
        check(foundUs, "getAvailableLocales contains US");

        check(!Locale.US.getDisplayLanguage().isEmpty(), "US displayLanguage");
        check(!Locale.US.getDisplayCountry().isEmpty(), "US displayCountry");
        check(!Locale.US.getDisplayName(Locale.US).isEmpty(), "US displayName(US)");
        check("".equals(Locale.ROOT.getDisplayLanguage()), "ROOT displayLanguage empty");
        check("".equals(Locale.ROOT.getDisplayCountry()), "ROOT displayCountry empty");

        boolean threw = false;
        try { Locale.US.getDisplayName(null); } catch (NullPointerException e) { threw = true; }
        check(threw, "getDisplayName(null) NPE");

        Locale.Builder b = new Locale.Builder();
        check(Locale.ROOT.equals(b.build()), "empty builder -> ROOT");
        b.setLanguage("FR").setRegion("ca");
        Locale frCa = b.build();
        check("fr".equals(frCa.getLanguage()) && "CA".equals(frCa.getCountry()), "builder fr-CA");
        b.setLocale(frCa).setLanguage("en").setRegion("US");
        check(Locale.US.equals(b.build()), "builder -> US");
        b.setScript("latn").clearExtensions();
        check("Latn".equals(b.build().getScript()), "builder script");
        b.clear();
        check(Locale.ROOT.equals(b.build()), "builder clear -> ROOT");

        threw = false;
        try { b.setLocale(null); } catch (NullPointerException e) { threw = true; }
        check(threw, "builder.setLocale(null) NPE");
    }

    private static final class CountingFactory implements ThreadFactory {
        final AtomicInteger count = new AtomicInteger();
        final String prefix;
        CountingFactory(String p) { this.prefix = p; }
        @Override
        public Thread newThread(Runnable r) {
            return new Thread(r, prefix + count.incrementAndGet());
        }
    }

    private static void testExecutorsAndActiveCount() throws Exception {
        ThreadFactory dtf = Executors.defaultThreadFactory();
        check(dtf != null && (dtf instanceof ThreadFactory), "defaultThreadFactory");
        check(!(dtf instanceof Runnable), "defaultThreadFactory not Runnable");
        Thread dt = dtf.newThread(new Runnable() { @Override public void run() {} });
        check(dt != null && !dt.isDaemon() && dt.getName().contains("thread-"), "default TF thread");

        final AtomicInteger ran = new AtomicInteger();
        Callable<String> c = Executors.callable(new Runnable() {
            @Override public void run() { ran.incrementAndGet(); }
        }, "done-val");
        check("done-val".equals(c.call()) && ran.get() == 1, "Executors.callable direct");

        CountingFactory cf = new CountingFactory("fx-");
        ExecutorService fixed = Executors.newFixedThreadPool(2, cf);
        Future<String> f = fixed.submit(c);
        check("done-val".equals(f.get()) && ran.get() == 2 && cf.count.get() >= 1, "newFixedThreadPool(TF)");
        fixed.shutdown();
        check(fixed.awaitTermination(5, TimeUnit.SECONDS), "fixed terminated");

        CountingFactory cf1 = new CountingFactory("sg-");
        ExecutorService single = Executors.newSingleThreadExecutor(cf1);
        check("done-val".equals(single.submit(c).get()) && cf1.count.get() == 1, "newSingleThreadExecutor(TF)");
        single.shutdown();
        check(single.awaitTermination(5, TimeUnit.SECONDS), "single terminated");

        CountingFactory cf2 = new CountingFactory("ca-");
        ExecutorService cached = Executors.newCachedThreadPool(cf2);
        check("done-val".equals(cached.submit(c).get()) && cf2.count.get() >= 1, "newCachedThreadPool(TF)");
        cached.shutdown();
        check(cached.awaitTermination(5, TimeUnit.SECONDS), "cached terminated");

        ThreadPoolExecutor tpe = new ThreadPoolExecutor(
                2, 2, 0L, TimeUnit.MILLISECONDS, new LinkedBlockingQueue<Runnable>());
        check(tpe.getActiveCount() == 0, "initial activeCount 0");
        final CountDownLatch entered = new CountDownLatch(2);
        final CountDownLatch release = new CountDownLatch(1);
        for (int i = 0; i < 2; i++) {
            tpe.execute(new Runnable() {
                @Override
                public void run() {
                    entered.countDown();
                    try { release.await(5, TimeUnit.SECONDS); } catch (InterruptedException e) {}
                }
            });
        }
        check(entered.await(5, TimeUnit.SECONDS), "both workers entered");
        check(tpe.getActiveCount() == 2, "activeCount == 2");
        release.countDown();
        tpe.shutdown();
        check(tpe.awaitTermination(5, TimeUnit.SECONDS), "tpe terminated");
        check(tpe.getActiveCount() == 0, "final activeCount 0");

        ThreadPoolExecutor raw = new ThreadPoolExecutor(
                1, 1, 0L, TimeUnit.MILLISECONDS, new LinkedBlockingQueue<Runnable>());
        ExecutorService unconf = Executors.unconfigurableExecutorService(raw);
        check(!(unconf instanceof ThreadPoolExecutor), "unconfigurable not ThreadPoolExecutor");
        check("done-val".equals(unconf.submit(c).get()), "unconfigurable submit");
        unconf.shutdown();
        check(unconf.awaitTermination(5, TimeUnit.SECONDS) && raw.isShutdown(), "unconfigurable shutdown");

        final ThreadPoolExecutor[] rejExec = new ThreadPoolExecutor[1];
        ThreadPoolExecutor raw2 = new ThreadPoolExecutor(
                2, 2, 0L, TimeUnit.MILLISECONDS, new LinkedBlockingQueue<Runnable>());
        raw2.setRejectedExecutionHandler(new RejectedExecutionHandler() {
            @Override
            public void rejectedExecution(Runnable r, ThreadPoolExecutor executor) {
                rejExec[0] = executor;
            }
        });
        ExecutorService unconf2 = Executors.unconfigurableExecutorService(raw2);
        ExecutorService unconf3 = Executors.unconfigurableExecutorService(unconf2);
        final CountDownLatch mixIn = new CountDownLatch(2);
        final CountDownLatch mixGo = new CountDownLatch(1);
        final AtomicInteger mixDone = new AtomicInteger();
        Runnable mixTask = new Runnable() {
            @Override
            public void run() {
                mixIn.countDown();
                try { mixGo.await(5, TimeUnit.SECONDS); } catch (InterruptedException e) {}
                mixDone.incrementAndGet();
            }
        };
        raw2.execute(mixTask);
        Future<?> f2 = unconf2.submit(mixTask);
        check(mixIn.await(5, TimeUnit.SECONDS), "mixed raw/unconf both entered");
        check(raw2.getActiveCount() == 2, "mixed activeCount == 2");
        Future<String> f3 = unconf3.submit(c);
        mixGo.countDown();
        check("done-val".equals(f3.get()), "nested unconf submit");
        f2.get();
        unconf3.shutdown();
        check(unconf3.awaitTermination(5, TimeUnit.SECONDS) && raw2.isTerminated(), "mixed terminated");
        check(mixDone.get() == 2, "mixed both finished");

        unconf2.submit(new Runnable() { @Override public void run() {} });
        check(rejExec[0] == raw2, "rejected handler gets owning ThreadPoolExecutor");
    }

    @SuppressWarnings({"unchecked", "rawtypes"})
    private static void testAtomicFieldUpdaters() throws Exception {
        final Node n = new Node();
        IV_UPD.set(n, 10);
        check(IV_UPD.get(n) == 10, "AIFU get/set");
        check(IV_UPD.compareAndSet(n, 10, 20), "AIFU CAS hit");
        check(!IV_UPD.compareAndSet(n, 10, 30), "AIFU CAS miss");
        check(IV_UPD.getAndSet(n, 5) == 20, "AIFU getAndSet");
        check(IV_UPD.getAndIncrement(n) == 5 && IV_UPD.incrementAndGet(n) == 7, "AIFU inc");
        check(IV_UPD.getAndDecrement(n) == 7 && IV_UPD.decrementAndGet(n) == 5, "AIFU dec");
        check(IV_UPD.getAndAdd(n, 10) == 5 && IV_UPD.addAndGet(n, -3) == 12, "AIFU add");
        IV_UPD.lazySet(n, 0);
        check(IV_UPD.get(n) == 0, "AIFU lazySet");

        LV_UPD.set(n, 100L);
        check(LV_UPD.get(n) == 100L && LV_UPD.compareAndSet(n, 100L, 200L), "ALFU CAS");
        check(LV_UPD.getAndSet(n, 0L) == 200L, "ALFU getAndSet");
        check(LV_UPD.incrementAndGet(n) == 1L && LV_UPD.getAndIncrement(n) == 1L, "ALFU inc");
        check(LV_UPD.decrementAndGet(n) == 1L && LV_UPD.getAndDecrement(n) == 1L, "ALFU dec");
        check(LV_UPD.addAndGet(n, 0x100000000L) == 0x100000000L, "ALFU 64-bit add");
        LV_UPD.set(n, 0L);

        RV_UPD.set(n, "a");
        check("a".equals(RV_UPD.get(n)) && RV_UPD.compareAndSet(n, "a", "b"), "ARFU CAS");
        check("b".equals(RV_UPD.getAndSet(n, "c")), "ARFU getAndSet");
        RV_UPD.lazySet(n, "d");
        check("d".equals(RV_UPD.get(n)), "ARFU lazySet");
        RV_UPD.set(n, null);
        check(RV_UPD.get(n) == null, "ARFU null");

        // Error checks
        boolean threw = false;
        try { AtomicIntegerFieldUpdater.newUpdater(Node.class, "plainInt"); } catch (IllegalArgumentException e) { threw = true; }
        check(threw, "non-volatile IAE");
        threw = false;
        try { AtomicIntegerFieldUpdater.newUpdater(Node.class, "staticInt"); } catch (IllegalArgumentException e) { threw = true; }
        check(threw, "static IAE");
        threw = false;
        try { AtomicIntegerFieldUpdater.newUpdater(Node.class, "lv"); } catch (IllegalArgumentException e) { threw = true; }
        check(threw, "wrong type IAE");
        threw = false;
        try { AtomicIntegerFieldUpdater.newUpdater(Node.class, "missing"); } catch (RuntimeException e) { threw = true; }
        check(threw, "missing field RE");
        threw = false;
        try { IV_UPD.get(null); } catch (ClassCastException e) { threw = true; }
        check(threw, "null target CCE");
        threw = false;
        try { ((AtomicReferenceFieldUpdater) RV_UPD).set(n, Integer.valueOf(1)); } catch (ClassCastException e) { threw = true; }
        check(threw, "ARFU wrong value CCE");

        // Multi-threaded stress
        Thread[] ts = new Thread[4];
        for (int t = 0; t < 4; t++) {
            final int tid = t;
            ts[t] = new Thread(new Runnable() {
                @Override
                public void run() {
                    for (int i = 0; i < 5000; i++) {
                        IV_UPD.incrementAndGet(n);
                        LV_UPD.addAndGet(n, 2L);
                        String cur;
                        String next = "v" + tid;
                        do { cur = RV_UPD.get(n); } while (!RV_UPD.compareAndSet(n, cur, next));
                    }
                }
            });
            ts[t].start();
        }
        for (Thread th : ts) th.join();
        check(IV_UPD.get(n) == 20000, "MT AIFU == 20000");
        check(LV_UPD.get(n) == 40000L, "MT ALFU == 40000");
        String last = RV_UPD.get(n);
        check(last != null && last.startsWith("v"), "MT ARFU valid");
    }

    public static void main(String[] args) throws Exception {
        testNumberSubclass();
        testStringBuilderInsert();
        testLocaleAndBuilder();
        testExecutorsAndActiveCount();
        testAtomicFieldUpdaters();
        System.out.println("FR57_EXTRAS_OK");
    }
}
