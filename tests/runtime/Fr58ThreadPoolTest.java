import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.BlockingQueue;
import java.util.concurrent.Callable;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Future;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.RejectedExecutionHandler;
import java.util.concurrent.ThreadFactory;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

public class Fr58ThreadPoolTest {
    private static void check(boolean cond, String msg) {
        if (!cond) {
            throw new AssertionError("FAILED: " + msg);
        }
    }

    // Named concrete ThreadFactory (never called directly from Java: tests RTA retention).
    private static final class NamedThreadFactory implements ThreadFactory {
        private final String prefix;
        private final boolean daemon;
        private final AtomicInteger created = new AtomicInteger();

        NamedThreadFactory(String prefix, boolean daemon) {
            this.prefix = prefix;
            this.daemon = daemon;
        }

        @Override
        public Thread newThread(Runnable r) {
            int id = created.incrementAndGet();
            Thread t = new Thread(r, prefix + id);
            t.setDaemon(daemon);
            return t;
        }

        int createdCount() {
            return created.get();
        }
    }

    // Named concrete RejectedExecutionHandler (never called directly from Java: tests RTA retention).
    private static final class RecordingRejectedHandler implements RejectedExecutionHandler {
        final AtomicInteger count = new AtomicInteger();
        final AtomicReference<Runnable> lastTask = new AtomicReference<>();
        final AtomicReference<ThreadPoolExecutor> lastExec = new AtomicReference<>();

        @Override
        public void rejectedExecution(Runnable r, ThreadPoolExecutor executor) {
            lastTask.set(r);
            lastExec.set(executor);
            count.incrementAndGet();
        }
    }

    // Subclass with both primitive and reference fields to catch layout/mutex corruption.
    private static class MyPool extends ThreadPoolExecutor {
        long magicA;
        int executedTasks;
        String label;
        String[] refs;
        long magicB;
        final AtomicInteger executeCalls = new AtomicInteger();

        MyPool(int core, int max, long keepAlive, TimeUnit unit,
               BlockingQueue<Runnable> queue, ThreadFactory tf) {
            super(core, max, keepAlive, unit, queue, tf);
            initFields("pool6-" + core + "-" + max);
        }

        MyPool(int core, int max, long keepAlive, TimeUnit unit,
               BlockingQueue<Runnable> queue, ThreadFactory tf,
               RejectedExecutionHandler handler) {
            super(core, max, keepAlive, unit, queue, tf, handler);
            initFields("pool7-" + core + "-" + max);
        }

        private void initFields(String tag) {
            this.magicA = 0x1122334455667788L;
            this.executedTasks = 1337;
            this.label = tag;
            this.refs = new String[] {tag + ":0", tag + ":1", tag + ":2"};
            this.magicB = 0x7766554433221100L;
        }

        @Override
        public void execute(Runnable command) {
            executeCalls.incrementAndGet();
            super.execute(command);
        }

        void verifyFields(String expectedTag) {
            check(magicA == 0x1122334455667788L, "magicA corrupted: " + magicA);
            check(executedTasks == 1337, "executedTasks corrupted: " + executedTasks);
            check(expectedTag.equals(label), "label corrupted: " + label);
            check(refs != null && refs.length == 3, "refs array corrupted");
            check((expectedTag + ":0").equals(refs[0]), "refs[0] corrupted");
            check((expectedTag + ":1").equals(refs[1]), "refs[1] corrupted");
            check((expectedTag + ":2").equals(refs[2]), "refs[2] corrupted");
            check(magicB == 0x7766554433221100L, "magicB corrupted: " + magicB);
        }

        void callProtectedHooks() {
            super.beforeExecute(Thread.currentThread(), () -> {});
            super.afterExecute(() -> {}, null);
            super.terminated();
        }
    }

    // Two-level subclass verifying inherited McjExecutorObj base offset propagation.
    private static final class SubPool extends MyPool {
        final long subMagic = 0x5A5A5A5A5A5A5A5AL;
        final String subTag;

        SubPool(int core, int max, long keepAlive, TimeUnit unit,
                BlockingQueue<Runnable> queue, ThreadFactory tf,
                RejectedExecutionHandler handler, String subTag) {
            super(core, max, keepAlive, unit, queue, tf, handler);
            this.subTag = subTag;
        }

        void verifySubFields(String expectedParent, String expectedSub) {
            verifyFields(expectedParent);
            check(subMagic == 0x5A5A5A5A5A5A5A5AL, "subMagic corrupted");
            check(expectedSub.equals(subTag), "subTag corrupted");
        }
    }

    private static void triggerGcChurn() {
        List<byte[]> junk = new ArrayList<>();
        for (int i = 0; i < 64; i++) {
            junk.add(new byte[32768]);
        }
        junk.clear();
        System.gc();
    }

    private static void testSubclassSixArgAndGc() throws Exception {
        BlockingQueue<Runnable> q = new LinkedBlockingQueue<>();
        NamedThreadFactory tf = new NamedThreadFactory("fr58-w6-", true);
        MyPool pool = new MyPool(2, 4, 30L, TimeUnit.SECONDS, q, tf);
        pool.verifyFields("pool6-2-4");
        pool.callProtectedHooks();

        check(pool.getQueue() == q, "getQueue identity mismatch");
        check(pool.getThreadFactory() == tf, "getThreadFactory identity mismatch");
        check(pool.getCorePoolSize() == 2, "getCorePoolSize != 2");
        check(pool.getMaximumPoolSize() == 4, "getMaximumPoolSize != 4");
        check(pool.getKeepAliveTime(TimeUnit.SECONDS) == 30L, "getKeepAliveTime != 30s");
        check(!pool.allowsCoreThreadTimeOut(), "allowsCoreThreadTimeOut should default false");

        pool.allowCoreThreadTimeOut(true);
        check(pool.allowsCoreThreadTimeOut(), "allowsCoreThreadTimeOut should be true");
        pool.allowCoreThreadTimeOut(false);
        check(!pool.allowsCoreThreadTimeOut(), "allowsCoreThreadTimeOut should be false");
        pool.allowCoreThreadTimeOut(true);

        // Verify GC keeps queue, factory, and subclass fields intact while pool is live.
        triggerGcChurn();
        pool.verifyFields("pool6-2-4");
        check(pool.getQueue() == q, "getQueue lost after GC");
        check(pool.getThreadFactory() == tf, "getThreadFactory lost after GC");

        int nTasks = 64;
        CountDownLatch execLatch = new CountDownLatch(nTasks);
        AtomicInteger badNames = new AtomicInteger();
        AtomicInteger nonDaemon = new AtomicInteger();
        AtomicInteger sum = new AtomicInteger();

        for (int i = 0; i < nTasks; i++) {
            final int val = i + 1;
            ExecutorService es = pool;
            es.execute(() -> {
                Thread cur = Thread.currentThread();
                if (!cur.getName().startsWith("fr58-w6-")) badNames.incrementAndGet();
                if (!cur.isDaemon()) nonDaemon.incrementAndGet();
                sum.addAndGet(val);
                execLatch.countDown();
            });
        }
        check(execLatch.await(15, TimeUnit.SECONDS), "execute tasks timed out");
        check(sum.get() == nTasks * (nTasks + 1) / 2, "execute sum mismatch: " + sum.get());
        check(badNames.get() == 0, "custom ThreadFactory name not used: " + badNames.get());
        check(nonDaemon.get() == 0, "custom ThreadFactory daemon flag not applied");
        check(tf.createdCount() >= 1 && tf.createdCount() <= 4,
              "unexpected worker count: " + tf.createdCount());
        check(pool.executeCalls.get() == nTasks, "MyPool.execute override count mismatch");

        // Submit Runnable and Callable tasks with concurrent GC churn.
        List<Future<Integer>> futs = new ArrayList<>();
        for (int i = 0; i < 32; i++) {
            final int v = i * 3 + 1;
            Callable<Integer> task = () -> {
                Thread cur = Thread.currentThread();
                check(cur.getName().startsWith("fr58-w6-"), "callable worker name mismatch");
                return v;
            };
            futs.add(pool.submit(task));
            if ((i & 7) == 7) triggerGcChurn();
        }
        int fsum = 0;
        for (int i = 0; i < futs.size(); i++) {
            fsum += futs.get(i).get();
        }
        check(fsum == 32 * 31 * 3 / 2 + 32, "submit callable sum mismatch: " + fsum);

        Future<?> rfut = pool.submit(() -> {
            check(Thread.currentThread().getName().startsWith("fr58-w6-"), "runnable worker name");
        });
        check(rfut.get() == null, "submit(Runnable).get() should return null");

        pool.verifyFields("pool6-2-4");
        check(pool.getQueue() == q, "getQueue changed after execution");

        // Set custom RejectedExecutionHandler, verify NPE on null, and trigger rejection post-shutdown.
        boolean npeThrown = false;
        try {
            pool.setRejectedExecutionHandler(null);
        } catch (NullPointerException expected) {
            npeThrown = true;
        }
        check(npeThrown, "setRejectedExecutionHandler(null) must throw NPE");

        RecordingRejectedHandler handler = new RecordingRejectedHandler();
        pool.setRejectedExecutionHandler(handler);
        triggerGcChurn();
        check(pool.getRejectedExecutionHandler() == handler, "getRejectedExecutionHandler mismatch");

        pool.shutdown();
        check(pool.isShutdown(), "isShutdown should be true");
        check(pool.awaitTermination(15, TimeUnit.SECONDS), "awaitTermination failed");
        check(pool.isTerminated(), "isTerminated should be true");

        Runnable rejectedTask = () -> {};
        pool.execute(rejectedTask);
        check(handler.count.get() == 1, "custom rejectedExecution not called: " + handler.count.get());
        check(handler.lastTask.get() == rejectedTask, "rejected task mismatch");
        check(handler.lastExec.get() == pool, "rejected executor mismatch");

        // Post-shutdown submit(Callable) must pass a non-null Runnable wrapper whose run() completes Future.
        Callable<Integer> rejectedCal = () -> 99;
        Future<Integer> rejectedFut = pool.submit(rejectedCal);
        check(handler.count.get() == 2, "submit(Callable) rejection count != 2");
        Runnable wrappedCal = handler.lastTask.get();
        check(wrappedCal != null, "submit(Callable) rejectedExecution received null Runnable");
        check(handler.lastExec.get() == pool, "submit(Callable) rejected executor mismatch");
        wrappedCal.run();
        check(rejectedFut.get() == 99, "wrapped rejected Callable future did not complete with 99");

        pool.verifyFields("pool6-2-4");
    }

    private static void testSevenArgSubPoolAndLambdas() throws Exception {
        BlockingQueue<Runnable> q = new LinkedBlockingQueue<>();
        AtomicInteger lamThreads = new AtomicInteger();
        ThreadFactory lamTf = r -> new Thread(r, "fr58-lam-" + lamThreads.incrementAndGet());
        AtomicInteger lamRejects = new AtomicInteger();
        RejectedExecutionHandler lamHandler = (r, e) -> {
            check(r != null, "lambda handler runnable null");
            check(e != null && e.isShutdown(), "lambda handler executor not shutdown");
            lamRejects.incrementAndGet();
        };

        SubPool sp = new SubPool(0, 3, 500L, TimeUnit.MILLISECONDS, q, lamTf, lamHandler, "sub-ok");
        sp.verifySubFields("pool7-0-3", "sub-ok");
        check(sp.getQueue() == q, "SubPool getQueue mismatch");
        check(sp.getCorePoolSize() == 0, "SubPool core != 0");
        check(sp.getMaximumPoolSize() == 3, "SubPool max != 3");
        check(sp.getKeepAliveTime(TimeUnit.MILLISECONDS) == 500L, "SubPool keepAlive != 500ms");

        sp.setCorePoolSize(1);
        sp.setMaximumPoolSize(4);
        check(sp.getCorePoolSize() == 1, "setCorePoolSize failed");
        check(sp.getMaximumPoolSize() == 4, "setMaximumPoolSize failed");

        List<Future<String>> futs = new ArrayList<>();
        for (int i = 0; i < 24; i++) {
            final int id = i;
            Callable<String> task = () -> Thread.currentThread().getName() + ":" + id;
            futs.add(sp.submit(task));
        }
        for (int i = 0; i < 24; i++) {
            String res = futs.get(i).get();
            check(res.startsWith("fr58-lam-") && res.endsWith(":" + i), "lambda tf result: " + res);
        }
        check(lamThreads.get() >= 1 && lamThreads.get() <= 4, "lambda tf count: " + lamThreads.get());

        sp.shutdown();
        check(sp.awaitTermination(15, TimeUnit.SECONDS), "SubPool awaitTermination failed");
        sp.execute(() -> {});
        check(lamRejects.get() == 1, "lambda RejectedExecutionHandler count != 1");
        Callable<String> lamRejCal = () -> "rejected-cal";
        sp.submit(lamRejCal);
        check(lamRejects.get() == 2, "lambda RejectedExecutionHandler submit(Callable) count != 2");
        sp.verifySubFields("pool7-0-3", "sub-ok");
    }

    private static void testValidationAndPolicies() throws Exception {
        BlockingQueue<Runnable> q = new LinkedBlockingQueue<>();
        NamedThreadFactory tf = new NamedThreadFactory("fr58-val-", true);

        // keepAlive == 0 -> allowCoreThreadTimeOut(true) must throw IAE.
        ThreadPoolExecutor zeroKeep = new ThreadPoolExecutor(1, 2, 0L, TimeUnit.SECONDS, q, tf);
        boolean iae = false;
        try {
            zeroKeep.allowCoreThreadTimeOut(true);
        } catch (IllegalArgumentException expected) {
            iae = true;
        }
        check(iae, "allowCoreThreadTimeOut(true) with keepAlive=0 must throw IAE");
        zeroKeep.allowCoreThreadTimeOut(false);
        zeroKeep.setKeepAliveTime(1L, TimeUnit.SECONDS);
        zeroKeep.allowCoreThreadTimeOut(true);
        boolean iae2 = false;
        try {
            zeroKeep.setKeepAliveTime(0L, TimeUnit.SECONDS);
        } catch (IllegalArgumentException expected) {
            iae2 = true;
        }
        check(iae2, "setKeepAliveTime(0) while allowCoreThreadTimeOut=true must throw IAE");

        // Default handler throws RejectedExecutionException on execute after shutdown.
        zeroKeep.shutdown();
        check(zeroKeep.awaitTermination(5, TimeUnit.SECONDS), "zeroKeep awaitTermination");
        boolean rej = false;
        try {
            zeroKeep.execute(() -> {});
        } catch (RejectedExecutionException expected) {
            rej = true;
        }
        check(rej, "default handler should throw RejectedExecutionException after shutdown");

        // CallerRunsPolicy: runs on caller if pool not shutdown, no-op if shutdown.
        ThreadPoolExecutor callerPool = new ThreadPoolExecutor(
                1, 1, 1L, TimeUnit.SECONDS, new LinkedBlockingQueue<>(),
                new ThreadPoolExecutor.CallerRunsPolicy());
        AtomicInteger callerRan = new AtomicInteger();
        callerPool.getRejectedExecutionHandler().rejectedExecution(callerRan::incrementAndGet, callerPool);
        check(callerRan.get() == 1, "CallerRunsPolicy should run task when not shutdown");
        boolean callerNpe = false;
        try {
            callerPool.getRejectedExecutionHandler().rejectedExecution(null, callerPool);
        } catch (NullPointerException expected) {
            callerNpe = true;
        }
        check(callerNpe, "CallerRunsPolicy.rejectedExecution(null, activePool) must throw NPE");
        callerPool.shutdown();
        check(callerPool.awaitTermination(5, TimeUnit.SECONDS), "callerPool awaitTermination");
        callerPool.execute(callerRan::incrementAndGet);
        check(callerRan.get() == 1, "CallerRunsPolicy should not run task after shutdown");

        // ThreadFactory returning null / throwing must roll back worker counts cleanly.
        ThreadFactory nullTf = r -> null;
        ThreadPoolExecutor nullPool = new ThreadPoolExecutor(
                1, 2, 1L, TimeUnit.SECONDS, new LinkedBlockingQueue<>(), nullTf);
        nullPool.execute(() -> {});
        check(nullPool.getPoolSize() == 0, "null ThreadFactory must not leave worker count > 0");
        nullPool.shutdownNow();
        check(nullPool.awaitTermination(5, TimeUnit.SECONDS), "nullPool awaitTermination hung");
        check(nullPool.isTerminated(), "nullPool should terminate cleanly");

        ThreadFactory throwingTf = r -> { throw new IllegalStateException("tf boom"); };
        ThreadPoolExecutor throwPool = new ThreadPoolExecutor(
                1, 2, 1L, TimeUnit.SECONDS, new LinkedBlockingQueue<>(), throwingTf);
        boolean tfThrew = false;
        try {
            throwPool.execute(() -> {});
        } catch (IllegalStateException expected) {
            tfThrew = true;
        }
        check(tfThrew, "throwing ThreadFactory exception not propagated");
        check(throwPool.getPoolSize() == 0, "throwing ThreadFactory must roll back worker count");
        throwPool.shutdownNow();
        check(throwPool.awaitTermination(5, TimeUnit.SECONDS), "throwPool awaitTermination hung");
        check(throwPool.isTerminated(), "throwPool should terminate cleanly");

        // Constructor NPE & IAE checks.
        int npeCount = 0;
        try { new ThreadPoolExecutor(1, 1, 1L, TimeUnit.SECONDS, null, tf); } catch (NullPointerException e) { npeCount++; }
        try { new ThreadPoolExecutor(1, 1, 1L, null, q, tf); } catch (NullPointerException e) { npeCount++; }
        try { new ThreadPoolExecutor(1, 1, 1L, TimeUnit.SECONDS, q, (ThreadFactory) null); } catch (NullPointerException e) { npeCount++; }
        try { new ThreadPoolExecutor(1, 1, 1L, TimeUnit.SECONDS, q, (RejectedExecutionHandler) null); } catch (NullPointerException e) { npeCount++; }
        try { new ThreadPoolExecutor(1, 1, 1L, TimeUnit.SECONDS, q, tf, null); } catch (NullPointerException e) { npeCount++; }
        check(npeCount == 5, "expected 5 ctor NPEs, got " + npeCount);

        int iaeCount = 0;
        try { new ThreadPoolExecutor(-1, 1, 1L, TimeUnit.SECONDS, q, tf); } catch (IllegalArgumentException e) { iaeCount++; }
        try { new ThreadPoolExecutor(1, 0, 1L, TimeUnit.SECONDS, q, tf); } catch (IllegalArgumentException e) { iaeCount++; }
        try { new ThreadPoolExecutor(2, 1, 1L, TimeUnit.SECONDS, q, tf); } catch (IllegalArgumentException e) { iaeCount++; }
        try { new ThreadPoolExecutor(1, 1, -1L, TimeUnit.SECONDS, q, tf); } catch (IllegalArgumentException e) { iaeCount++; }
        check(iaeCount == 4, "expected 4 ctor IAEs, got " + iaeCount);
    }

    private static void testSweepAfterUnreachable() throws Exception {
        for (int i = 0; i < 8; i++) {
            BlockingQueue<Runnable> q = new LinkedBlockingQueue<>();
            NamedThreadFactory tf = new NamedThreadFactory("fr58-sweep-" + i + "-", true);
            MyPool p = new MyPool(1, 2, 5L, TimeUnit.SECONDS, q, tf);
            Callable<Integer> task = () -> 42;
            Future<Integer> f = p.submit(task);
            check(f.get() == 42, "sweep pool task failed");
            p.shutdown();
            check(p.awaitTermination(10, TimeUnit.SECONDS), "sweep pool awaitTermination");
        }
        triggerGcChurn();
        triggerGcChurn();
    }

    public static void main(String[] args) throws Exception {
        testSubclassSixArgAndGc();
        testSevenArgSubPoolAndLambdas();
        testValidationAndPolicies();
        testSweepAfterUnreachable();
        System.out.println("FR58_THREAD_POOL_OK");
    }
}
