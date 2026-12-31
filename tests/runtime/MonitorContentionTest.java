import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

// Heavy contention & correctness stress test for FR-39 single-futex McjMonitor
// (wait/notify/notifyAll, timeout, interrupt, re-entrancy, STW GC) and McjExecutorObj/Future.
public final class MonitorContentionTest {
    private static void check(boolean cond, String msg) {
        if (!cond) {
            throw new AssertionError("FAIL: " + msg);
        }
    }

    private static int sharedCounter = 0;

    private static void testHotMonitorWithReentrancyAndGc() throws Exception {
        final Object lock = new Object();
        final int threads = 24;
        final int iters = 5000;
        sharedCounter = 0;
        final CountDownLatch go = new CountDownLatch(1);
        final AtomicReference<Throwable> err = new AtomicReference<>();
        Thread[] ts = new Thread[threads];
        for (int t = 0; t < threads; t++) {
            final int tid = t;
            ts[t] = new Thread(() -> {
                try {
                    go.await();
                    for (int i = 0; i < iters; i++) {
                        synchronized (lock) {
                            synchronized (lock) {
                                synchronized (lock) {
                                    int v = sharedCounter;
                                    sharedCounter = v + 1;
                                }
                            }
                        }
                        if (((i + tid) & 63) == 0) {
                            byte[] trash = new byte[16384];
                            if (trash.length != 16384) throw new AssertionError();
                        }
                    }
                } catch (Throwable ex) {
                    err.compareAndSet(null, ex);
                }
            });
            ts[t].start();
        }
        go.countDown();
        for (Thread t : ts) t.join();
        if (err.get() != null) throw new AssertionError("hot monitor failed", err.get());
        check(sharedCounter == threads * iters,
            "counter mismatch: " + sharedCounter + " vs " + (threads * iters));
    }

    private static void testIllegalMonitorState() throws Exception {
        Object lock = new Object();
        boolean threw = false;
        try { lock.wait(1); } catch (IllegalMonitorStateException e) { threw = true; }
        check(threw, "wait without lock");
        threw = false;
        try { lock.notify(); } catch (IllegalMonitorStateException e) { threw = true; }
        check(threw, "notify without lock");
        threw = false;
        try { lock.notifyAll(); } catch (IllegalMonitorStateException e) { threw = true; }
        check(threw, "notifyAll without lock");
    }

    private static void testProducerConsumerWaitNotify() throws Exception {
        final Object lock = new Object();
        final int cap = 8;
        final int[] ring = new int[cap];
        final int[] headTailCount = new int[3]; // [head, tail, count]
        final int producers = 4;
        final int consumers = 4;
        final int perProducer = 500;
        final int total = producers * perProducer;
        final AtomicInteger consumed = new AtomicInteger();
        final long[] sumOut = new long[1];
        final AtomicReference<Throwable> err = new AtomicReference<>();

        Thread[] ps = new Thread[producers];
        for (int p = 0; p < producers; p++) {
            final int pid = p;
            ps[p] = new Thread(() -> {
                try {
                    for (int i = 1; i <= perProducer; i++) {
                        int val = pid * perProducer + i;
                        synchronized (lock) {
                            while (headTailCount[2] == cap) {
                                lock.wait();
                            }
                            ring[headTailCount[1]] = val;
                            headTailCount[1] = (headTailCount[1] + 1) % cap;
                            headTailCount[2]++;
                            lock.notifyAll();
                        }
                    }
                } catch (Throwable ex) {
                    err.compareAndSet(null, ex);
                }
            });
            ps[p].start();
        }
        Thread[] cs = new Thread[consumers];
        for (int c = 0; c < consumers; c++) {
            cs[c] = new Thread(() -> {
                try {
                    long local = 0;
                    while (true) {
                        int val;
                        synchronized (lock) {
                            while (headTailCount[2] == 0) {
                                if (consumed.get() >= total) {
                                    sumOut[0] += local;
                                    return;
                                }
                                lock.wait();
                            }
                            val = ring[headTailCount[0]];
                            headTailCount[0] = (headTailCount[0] + 1) % cap;
                            headTailCount[2]--;
                            consumed.incrementAndGet();
                            lock.notifyAll();
                        }
                        local += val;
                    }
                } catch (Throwable ex) {
                    err.compareAndSet(null, ex);
                }
            });
            cs[c].start();
        }
        for (Thread t : ps) t.join();
        for (Thread t : cs) t.join();
        if (err.get() != null) throw new AssertionError("prod/cons failed", err.get());
        long expected = (long) total * (total + 1) / 2L;
        check(sumOut[0] == expected, "sum mismatch: " + sumOut[0] + " vs " + expected);
    }

    private static void testNotifyAllAndReentrantWait() throws Exception {
        final Object lock = new Object();
        final int waiters = 16;
        final int[] gen = new int[1];
        final AtomicInteger arrived = new AtomicInteger();
        final AtomicReference<Throwable> err = new AtomicReference<>();

        for (int r = 1; r <= 10; r++) {
            final int target = r;
            arrived.set(0);
            Thread[] ts = new Thread[waiters];
            for (int i = 0; i < waiters; i++) {
                ts[i] = new Thread(() -> {
                    try {
                        synchronized (lock) {
                            synchronized (lock) {
                                arrived.incrementAndGet();
                                lock.notifyAll();
                                while (gen[0] < target) {
                                    lock.wait();
                                }
                                // Still holds monitor with recursion depth 2.
                                lock.notify();
                            }
                            lock.notify();
                        }
                    } catch (Throwable ex) {
                        err.compareAndSet(null, ex);
                    }
                });
                ts[i].start();
            }
            synchronized (lock) {
                while (arrived.get() < waiters) {
                    lock.wait();
                }
                gen[0] = target;
                lock.notifyAll();
            }
            for (Thread t : ts) t.join();
            if (err.get() != null) throw new AssertionError("notifyAll failed r=" + r, err.get());
        }
    }

    private static void testWaitTimeoutAndInterrupt() throws Exception {
        final Object lock = new Object();
        long t0 = System.nanoTime();
        synchronized (lock) {
            lock.wait(25);
        }
        long elapsedMs = (System.nanoTime() - t0) / 1_000_000L;
        check(elapsedMs >= 10, "wait(25) returned too early: " + elapsedMs + "ms");

        final CountDownLatch waiting = new CountDownLatch(1);
        final AtomicBoolean gotIntr = new AtomicBoolean(false);
        final AtomicBoolean cleared = new AtomicBoolean(false);
        final AtomicBoolean stillOwned = new AtomicBoolean(false);
        Thread waiter = new Thread(() -> {
            synchronized (lock) {
                waiting.countDown();
                try {
                    lock.wait();
                } catch (InterruptedException e) {
                    gotIntr.set(true);
                    cleared.set(!Thread.currentThread().isInterrupted());
                    lock.notify(); // must not throw IllegalMonitorStateException
                    stillOwned.set(true);
                }
            }
        });
        waiter.start();
        waiting.await();
        synchronized (lock) {
            waiter.interrupt();
        }
        waiter.join();
        check(gotIntr.get(), "expected InterruptedException");
        check(cleared.get(), "interrupt status should be cleared");
        check(stillOwned.get(), "monitor must be reacquired on interrupt");
    }

    private static void testExecutorAndFutures() throws Exception {
        final ExecutorService pool = Executors.newFixedThreadPool(16);
        try {
            final int n = 2000;
            final AtomicInteger completed = new AtomicInteger();
            final long[] partial = new long[16];
            List<Future<?>> futs = new ArrayList<>();
            for (int i = 0; i < n; i++) {
                final int v = i;
                final int slot = i & 15;
                futs.add(pool.submit(new Runnable() {
                    @Override
                    public void run() {
                        completed.incrementAndGet();
                        synchronized (partial) {
                            partial[slot] += (long) v * 2L + 1L;
                        }
                    }
                }));
            }
            for (int i = 0; i < n; i++) {
                Future<?> f = futs.get(i);
                f.get();
                check(f.isDone(), "future must be done after get()");
            }
            long sum = 0;
            for (int s = 0; s < 16; s++) sum += partial[s];
            check(completed.get() == n, "completed mismatch: " + completed.get());
            check(sum == (long) n * n, "executor sum mismatch: " + sum);

            // Nested submit + Future.get inside a small pool.
            final ExecutorService small = Executors.newFixedThreadPool(2);
            try {
                final int[] innerOut = new int[1];
                Future<?> outer = small.submit(new Runnable() {
                    @Override
                    public void run() {
                        Future<?> inner = small.submit(new Runnable() {
                            @Override
                            public void run() {
                                innerOut[0] = 42;
                            }
                        });
                        try {
                            inner.get();
                        } catch (Exception e) {
                            throw new RuntimeException(e);
                        }
                    }
                });
                outer.get();
                check(innerOut[0] == 42, "nested future mismatch: " + innerOut[0]);
            } finally {
                small.shutdown();
                check(small.awaitTermination(10, TimeUnit.SECONDS), "small pool term");
            }

            // Future.cancel on queued task behind a blocking task on a 1-thread pool.
            final ExecutorService single = Executors.newFixedThreadPool(1);
            try {
                final CountDownLatch blocker = new CountDownLatch(1);
                final CountDownLatch started = new CountDownLatch(1);
                Future<?> f1 = single.submit(new Runnable() {
                    @Override
                    public void run() {
                        started.countDown();
                        try { blocker.await(); } catch (InterruptedException e) {}
                    }
                });
                started.await();
                final AtomicBoolean ranCancelled = new AtomicBoolean(false);
                Future<?> f2 = single.submit(new Runnable() {
                    @Override
                    public void run() {
                        ranCancelled.set(true);
                    }
                });
                check(f2.cancel(false), "cancel queued future should return true");
                check(!f2.cancel(false), "second cancel should return false");
                check(f2.isDone(), "cancelled future should be done");
                blocker.countDown();
                f1.get();
                check(!ranCancelled.get(), "cancelled task must not run");
            } finally {
                single.shutdown();
                check(single.awaitTermination(10, TimeUnit.SECONDS), "single pool term");
            }
        } finally {
            pool.shutdown();
            check(pool.awaitTermination(10, TimeUnit.SECONDS), "pool term");
        }
    }

    public static void main(String[] args) throws Exception {
        testIllegalMonitorState();
        testHotMonitorWithReentrancyAndGc();
        testProducerConsumerWaitNotify();
        testNotifyAllAndReentrantWait();
        testWaitTimeoutAndInterrupt();
        testExecutorAndFutures();
        System.out.println("MONITOR_CONTENTION_OK");
    }
}
