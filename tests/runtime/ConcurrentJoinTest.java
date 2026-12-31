import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

// Regression test for FR-26 STW hardening: concurrent Thread.join() safety,
// timed join bounds, and monitor McjGcKeep under concurrent GC.
public final class ConcurrentJoinTest {
    private static void check(boolean cond, String msg) {
        if (!cond) {
            throw new AssertionError("FAIL: " + msg);
        }
    }

    private static void testUnstartedJoin() throws Exception {
        Thread t = new Thread(() -> {});
        t.join();
        t.join(10);
        check(!t.isAlive(), "unstarted thread should not be alive");
    }

    private static void testConcurrentJoin() throws Exception {
        final int rounds = 100;
        final int joiners = 8;
        final AtomicInteger failures = new AtomicInteger();
        for (int r = 0; r < rounds; r++) {
            final AtomicBoolean done = new AtomicBoolean(false);
            final CountDownLatch go = new CountDownLatch(1);
            final CountDownLatch targetStarted = new CountDownLatch(1);
            final Thread target = new Thread(() -> {
                targetStarted.countDown();
                try {
                    go.await();
                } catch (InterruptedException e) {
                    failures.incrementAndGet();
                }
                done.set(true);
            });
            target.start();
            targetStarted.await();

            Thread[] js = new Thread[joiners];
            final CountDownLatch ready = new CountDownLatch(joiners);
            for (int i = 0; i < joiners; i++) {
                final int idx = i;
                js[i] = new Thread(() -> {
                    ready.countDown();
                    try {
                        if ((idx & 1) == 0) {
                            target.join();
                        } else {
                            target.join(5000);
                        }
                        if (!done.get() || target.isAlive()) {
                            failures.incrementAndGet();
                        }
                    } catch (InterruptedException e) {
                        failures.incrementAndGet();
                    }
                });
                js[i].start();
            }
            ready.await();
            go.countDown();
            for (Thread j : js) {
                j.join();
            }
            check(done.get() && !target.isAlive(), "round " + r + " target still running");
        }
        check(failures.get() == 0, "concurrent join failures=" + failures.get());
    }

    private static void testTimedJoinAndInterrupt() throws Exception {
        final CountDownLatch started = new CountDownLatch(1);
        final CountDownLatch release = new CountDownLatch(1);
        final AtomicBoolean done = new AtomicBoolean(false);
        Thread target = new Thread(() -> {
            started.countDown();
            try {
                release.await();
            } catch (InterruptedException ignored) {
            }
            done.set(true);
        });
        target.start();
        started.await();

        long t0 = System.nanoTime();
        target.join(15);
        long elapsedMs = (System.nanoTime() - t0) / 1_000_000L;
        check(elapsedMs >= 5, "timed join returned too early: " + elapsedMs + "ms");
        check(!done.get(), "target should still be blocked");

        final AtomicBoolean sawInterrupt = new AtomicBoolean(false);
        final CountDownLatch waiterReady = new CountDownLatch(1);
        Thread waiter = new Thread(() -> {
            waiterReady.countDown();
            try {
                target.join();
            } catch (InterruptedException e) {
                sawInterrupt.set(true);
            }
        });
        waiter.start();
        waiterReady.await();
        Thread.sleep(15);
        waiter.interrupt();
        waiter.join();
        check(sawInterrupt.get(), "interrupted join should throw InterruptedException");

        release.countDown();
        target.join();
        check(done.get(), "target should finish after release");
    }

    private static void testMonitorAndGc() throws Exception {
        final AtomicBoolean stop = new AtomicBoolean(false);
        final AtomicReference<Object> slot = new AtomicReference<>();
        Thread[] workers = new Thread[8];
        for (int i = 0; i < 6; i++) {
            final int id = i;
            workers[i] = new Thread(() -> {
                while (!stop.get()) {
                    Object o;
                    if ((id & 1) == 0) {
                        o = new Object();
                        slot.set(o);
                    } else {
                        o = slot.getAndSet(null);
                        if (o == null) continue;
                    }
                    synchronized (o) {
                        if (id == 0) o.notifyAll();
                    }
                }
            });
        }
        for (int i = 6; i < 8; i++) {
            workers[i] = new Thread(() -> {
                while (!stop.get()) {
                    System.gc();
                }
            });
        }
        for (Thread w : workers) w.start();
        Thread.sleep(250);
        stop.set(true);
        for (Thread w : workers) w.join();
    }

    public static void main(String[] args) throws Exception {
        testUnstartedJoin();
        testConcurrentJoin();
        testTimedJoinAndInterrupt();
        testMonitorAndGc();
        System.out.println("CONCURRENT_JOIN_OK");
    }
}
