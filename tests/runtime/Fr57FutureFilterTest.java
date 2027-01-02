import java.io.File;
import java.io.FilenameFilter;
import java.util.Arrays;
import java.util.Comparator;
import java.util.concurrent.Callable;
import java.util.concurrent.CancellationException;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.FutureTask;
import java.util.concurrent.RunnableFuture;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

public class Fr57FutureFilterTest {
    private static void check(String msg, boolean cond) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    static class SubFutureTask extends FutureTask<String> {
        final long sentinelA = 0x1122334455667788L;
        final String tag;
        final int sentinelB = 0x13572468;
        final AtomicInteger doneCount = new AtomicInteger(0);
        volatile String doneSnapshot;

        SubFutureTask(Callable<String> c, String tag) {
            super(c);
            this.tag = tag;
        }

        SubFutureTask(Runnable r, String res, String tag) {
            super(r, res);
            this.tag = tag;
        }

        @Override
        protected void done() {
            super.done();
            doneCount.incrementAndGet();
            doneSnapshot = tag + ":" + isDone() + ":" + isCancelled();
        }

        boolean runResetOnce() {
            return runAndReset();
        }

        void manualSet(String v) {
            set(v);
        }

        void manualFail(Throwable t) {
            setException(t);
        }
    }

    static class DualFilterComparator implements FilenameFilter, Comparator<String> {
        @Override
        public boolean accept(File dir, String name) {
            return name.startsWith("keep_");
        }

        @Override
        public int compare(String a, String b) {
            return a.compareTo(b);
        }
    }

    private static void testFutureTask() throws Exception {
        // 1. FutureTask(Callable)
        FutureTask<Integer> ft1 = new FutureTask<Integer>(new Callable<Integer>() {
            @Override
            public Integer call() {
                return 42;
            }
        });
        check("ft1 !done", !ft1.isDone());
        check("ft1 !cancelled", !ft1.isCancelled());
        check("ft1 toString pending", ft1.toString().contains("[Not completed"));
        check("ft1 instanceof RunnableFuture", ft1 instanceof RunnableFuture);
        check("ft1 instanceof Future", ft1 instanceof Future);
        check("ft1 instanceof Runnable", ft1 instanceof Runnable);
        ft1.run();
        check("ft1 done", ft1.isDone());
        check("ft1 !cancelled after run", !ft1.isCancelled());
        check("ft1 get", Integer.valueOf(42).equals(ft1.get()));
        check("ft1 get via Future", Integer.valueOf(42).equals(((Future<Integer>) ft1).get()));
        check("ft1 get timed", Integer.valueOf(42).equals(ft1.get(1, TimeUnit.MILLISECONDS)));
        check("ft1 cancel after done", !ft1.cancel(true));
        check("ft1 toString normal", ft1.toString().contains("[Completed normally]"));

        // 2. FutureTask(Runnable, result) + Runnable dispatch + idempotent run()
        final AtomicInteger runHits = new AtomicInteger(0);
        FutureTask<String> ft2 = new FutureTask<String>(new Runnable() {
            @Override
            public void run() {
                runHits.incrementAndGet();
            }
        }, "ok-res");
        ((Runnable) ft2).run();
        ft2.run();
        check("ft2 runHits == 1", runHits.get() == 1);
        check("ft2 get", "ok-res".equals(ft2.get()));

        // 3. Null checks on ctors and timed get
        boolean npe = false;
        try { new FutureTask<String>((Callable<String>) null); } catch (NullPointerException e) { npe = true; }
        check("ctor(null Callable) NPE", npe);
        npe = false;
        try { new FutureTask<String>((Runnable) null, "x"); } catch (NullPointerException e) { npe = true; }
        check("ctor(null Runnable) NPE", npe);
        npe = false;
        try { ft1.get(1, null); } catch (NullPointerException e) { npe = true; }
        check("get(null TimeUnit) NPE", npe);

        // 4. Blocking get across threads + TimeoutException
        final CountDownLatch gate = new CountDownLatch(1);
        final FutureTask<String> ftBlock = new FutureTask<String>(new Callable<String>() {
            @Override
            public String call() throws Exception {
                gate.await();
                return "unblocked";
            }
        });
        Thread worker = new Thread(ftBlock);
        worker.start();
        boolean timedOut = false;
        try {
            ftBlock.get(20, TimeUnit.MILLISECONDS);
        } catch (TimeoutException e) {
            timedOut = true;
        }
        check("ftBlock timedOut", timedOut);
        gate.countDown();
        check("ftBlock get", "unblocked".equals(ftBlock.get(5, TimeUnit.SECONDS)));
        worker.join();

        // 5. ExecutionException
        FutureTask<String> ftErr = new FutureTask<String>(new Callable<String>() {
            @Override
            public String call() {
                throw new IllegalArgumentException("boom");
            }
        });
        ftErr.run();
        check("ftErr done", ftErr.isDone());
        check("ftErr !cancelled", !ftErr.isCancelled());
        check("ftErr toString", ftErr.toString().contains("[Completed exceptionally:"));
        boolean gotExec = false;
        try {
            ftErr.get();
        } catch (ExecutionException e) {
            gotExec = e.getCause() instanceof IllegalArgumentException
                && "boom".equals(e.getCause().getMessage());
        }
        check("ftErr ExecutionException", gotExec);

        // 6. cancel(false) before run
        final AtomicBoolean ranCancelled = new AtomicBoolean(false);
        FutureTask<String> ftCancel = new FutureTask<String>(new Callable<String>() {
            @Override
            public String call() {
                ranCancelled.set(true);
                return "nope";
            }
        });
        check("ftCancel cancel(false)", ftCancel.cancel(false));
        check("ftCancel second cancel", !ftCancel.cancel(true));
        check("ftCancel isCancelled", ftCancel.isCancelled());
        check("ftCancel isDone", ftCancel.isDone());
        check("ftCancel toString", ftCancel.toString().contains("[Cancelled]"));
        ftCancel.run();
        check("ftCancel did not run", !ranCancelled.get());
        boolean gotCancel = false;
        try { ftCancel.get(); } catch (CancellationException e) { gotCancel = true; }
        check("ftCancel CancellationException", gotCancel);
        gotCancel = false;
        try { ((Future<String>) ftCancel).get(10, TimeUnit.MILLISECONDS); } catch (CancellationException e) { gotCancel = true; }
        check("ftCancel Future.get CancellationException", gotCancel);
        check("ftCancel Future.isCancelled", ((Future<String>) ftCancel).isCancelled());

        // 7. cancel(true) interrupts running thread
        final CountDownLatch started = new CountDownLatch(1);
        final CountDownLatch interrupted = new CountDownLatch(1);
        final FutureTask<String> ftIntr = new FutureTask<String>(new Callable<String>() {
            @Override
            public String call() {
                started.countDown();
                try {
                    Thread.sleep(5000);
                } catch (InterruptedException e) {
                    interrupted.countDown();
                }
                return "late";
            }
        });
        Thread tIntr = new Thread(ftIntr);
        tIntr.start();
        check("ftIntr started", started.await(5, TimeUnit.SECONDS));
        check("ftIntr cancel(true)", ftIntr.cancel(true));
        check("ftIntr interrupted", interrupted.await(5, TimeUnit.SECONDS));
        tIntr.join(5000);
        check("ftIntr isCancelled", ftIntr.isCancelled());

        // 8. runAndReset
        final AtomicInteger resetHits = new AtomicInteger(0);
        SubFutureTask ftReset = new SubFutureTask(new Runnable() {
            @Override
            public void run() {
                resetHits.incrementAndGet();
            }
        }, "ignored", "reset");
        check("runReset 1", ftReset.runResetOnce());
        check("runReset 2", ftReset.runResetOnce());
        check("runReset hits == 2", resetHits.get() == 2);
        check("runReset still !done", !ftReset.isDone());
        check("runReset doneCount == 0", ftReset.doneCount.get() == 0);
        ftReset.manualSet("final");
        check("runReset 3 after set", !ftReset.runResetOnce());
        check("runReset final get", "final".equals(ftReset.get()));
        check("runReset doneCount == 1", ftReset.doneCount.get() == 1);
        check("runReset snapshot", "reset:true:false".equals(ftReset.doneSnapshot));

        // 9. SubFutureTask with user fields + overridden done() + setException + GC stress
        SubFutureTask[] subs = new SubFutureTask[64];
        for (int i = 0; i < subs.length; i++) {
            final int idx = i;
            subs[i] = new SubFutureTask(new Callable<String>() {
                @Override
                public String call() {
                    return "val-" + idx;
                }
            }, "tag-" + idx);
        }
        System.gc();
        for (int i = 0; i < subs.length; i++) {
            SubFutureTask s = subs[i];
            check("sub sentinelA", s.sentinelA == 0x1122334455667788L);
            check("sub sentinelB", s.sentinelB == 0x13572468);
            check("sub tag", ("tag-" + i).equals(s.tag));
            if (i % 3 == 0) {
                s.run();
                check("sub get " + i, ("val-" + i).equals(s.get()));
                check("sub snap normal", ("tag-" + i + ":true:false").equals(s.doneSnapshot));
            } else if (i % 3 == 1) {
                s.cancel(false);
                check("sub snap cancel", ("tag-" + i + ":true:true").equals(s.doneSnapshot));
            } else {
                s.manualFail(new IllegalStateException("e-" + i));
                check("sub snap fail", ("tag-" + i + ":true:false").equals(s.doneSnapshot));
            }
            check("sub doneCount == 1", s.doneCount.get() == 1);
        }
        System.gc();
        for (int i = 0; i < subs.length; i++) {
            check("sub post-gc sentinelA", subs[i].sentinelA == 0x1122334455667788L);
            check("sub post-gc tag", ("tag-" + i).equals(subs[i].tag));
        }

        // 10. ExecutorService.submit(futureTask)
        ExecutorService exec = Executors.newSingleThreadExecutor();
        try {
            SubFutureTask submitted = new SubFutureTask(new Callable<String>() {
                @Override
                public String call() {
                    return "from-exec";
                }
            }, "exec");
            Future<?> outer = exec.submit(submitted);
            check("outer get null", outer.get() == null);
            check("submitted get", "from-exec".equals(submitted.get()));
            check("submitted doneCount", submitted.doneCount.get() == 1);
            check("submitted snap", "exec:true:false".equals(submitted.doneSnapshot));
        } finally {
            exec.shutdown();
            check("exec terminated", exec.awaitTermination(5, TimeUnit.SECONDS));
        }

        // 11. Large timed get timeout (overflow safety)
        check("ft1 Long.MAX_VALUE timeout", Integer.valueOf(42).equals(ft1.get(Long.MAX_VALUE, TimeUnit.DAYS)));
    }

    private static void deleteTree(File f) {
        if (f.isDirectory()) {
            File[] kids = f.listFiles();
            if (kids != null) {
                for (File k : kids) deleteTree(k);
            }
        }
        f.delete();
    }

    private static void testFilenameFilter() throws Exception {
        String tmp = System.getProperty("java.io.tmpdir", "/tmp");
        File dir = new File(tmp, "mcj-ff-test-" + System.nanoTime());
        check("mkdir", dir.mkdirs());
        try {
            File a = new File(dir, "keep_a.txt");
            File b = new File(dir, "drop_b.log");
            File c = new File(dir, "keep_c.txt");
            check("create a", a.createNewFile());
            check("create b", b.createNewFile());
            check("create c", c.createNewFile());

            // Non-directory returns null
            check("file listFiles(null) == null", a.listFiles((FilenameFilter) null) == null);
            check("file listFiles(filter) == null", a.listFiles((d, n) -> true) == null);
            check("file list(filter) == null", a.list((d, n) -> true) == null);

            // Null filter returns all entries
            File[] allFiles = dir.listFiles((FilenameFilter) null);
            check("null filter listFiles len == 3", allFiles != null && allFiles.length == 3);
            String[] allNames = dir.list((FilenameFilter) null);
            check("null filter list len == 3", allNames != null && allNames.length == 3);

            // Lambda FilenameFilter + GC inside callback
            File[] txts = dir.listFiles((d, name) -> {
                System.gc();
                return d == dir && name.endsWith(".txt");
            });
            check("lambda txts len == 2", txts != null && txts.length == 2);
            String[] txtNames = new String[] { txts[0].getName(), txts[1].getName() };
            Arrays.sort(txtNames);
            check("lambda txtNames", "keep_a.txt".equals(txtNames[0]) && "keep_c.txt".equals(txtNames[1]));

            // Anonymous FilenameFilter on list()
            String[] logs = dir.list(new FilenameFilter() {
                @Override
                public boolean accept(File d, String name) {
                    return name.endsWith(".log");
                }
            });
            check("anon logs len == 1", logs != null && logs.length == 1 && "drop_b.log".equals(logs[0]));

            // Class implementing both FilenameFilter and Comparator (no HK_COMPARE collision)
            DualFilterComparator dual = new DualFilterComparator();
            check("dual compare", dual.compare("a", "b") < 0);
            File[] keeps = dir.listFiles(dual);
            check("dual keeps len == 2", keeps != null && keeps.length == 2);
        } finally {
            deleteTree(dir);
        }
    }

    public static void main(String[] args) throws Exception {
        testFutureTask();
        testFilenameFilter();
        System.out.println("FR57_FUTURE_FILTER_OK");
    }
}
