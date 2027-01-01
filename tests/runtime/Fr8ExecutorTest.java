import java.util.ArrayList;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

// Ordered Future.get barriers, including the handoff between the last task of
// one wave and the first task of the next. No timing assumptions about parking.
public final class Fr8ExecutorTest {
    private static void check(boolean condition) {
        if (!condition) throw new AssertionError();
    }

    private static void stop(ExecutorService pool) throws InterruptedException {
        pool.shutdown();
        check(pool.awaitTermination(30, TimeUnit.SECONDS));
    }

    private static void waves() throws Exception {
        ExecutorService pool = Executors.newWorkStealingPool(8);
        try {
            var futures = new ArrayList<Future<Integer>>();
            int[] published = new int[512];
            for (int wave = 0; wave < 120; ++wave) {
                int width = 1 << (wave % 10);
                futures.clear();
                for (int i = 0; i < width; ++i) {
                    final int slot = i, value = 512 * wave + i + 1;
                    futures.add(pool.submit(() -> {
                        published[slot] = value;
                        return value;
                    }));
                }
                for (int i = 0; i < width; ++i) {
                    Future<Integer> f = futures.get(i);
                    check(f.get() == 512 * wave + i + 1);
                    check(f.isDone() && published[i] == f.get());
                }
            }
            Future<Integer> nested = pool.submit(() -> pool.submit(() -> 42).get());
            check(nested.get() == 42);
            Future<Integer> failed = pool.submit(() -> { throw new IllegalArgumentException("expected"); });
            try {
                failed.get();
                throw new AssertionError("missing exception");
            } catch (ExecutionException expected) {
                check(expected.getCause() instanceof IllegalArgumentException);
            }
        } finally {
            stop(pool);
        }
    }

    private static void waiters() throws Exception {
        ExecutorService pool = Executors.newSingleThreadExecutor();
        CountDownLatch release = new CountDownLatch(1);
        try {
            Future<Integer> task = pool.submit(() -> { release.await(); return 37; });
            Future<Integer> cancelled = pool.submit(() -> 1);
            check(cancelled.cancel(false) && cancelled.isDone());
            Thread.currentThread().interrupt();
            try {
                task.get();
                throw new AssertionError("missing interrupt");
            } catch (InterruptedException expected) {
                check(!Thread.interrupted());
            }
            Thread[] threads = new Thread[8];
            CountDownLatch started = new CountDownLatch(threads.length);
            AtomicInteger sum = new AtomicInteger();
            for (int i = 0; i < threads.length; ++i) {
                threads[i] = new Thread(() -> {
                    started.countDown();
                    try {
                        sum.addAndGet(task.get());
                    } catch (Exception e) {
                        throw new AssertionError(e);
                    }
                });
                threads[i].start();
            }
            check(started.await(30, TimeUnit.SECONDS));
            release.countDown();
            for (Thread thread : threads) thread.join();
            check(sum.get() == 37 * threads.length);
        } finally {
            release.countDown();
            stop(pool);
        }
    }

    public static void main(String[] args) throws Exception {
        waves();
        waiters();
        System.out.println("FR8_EXECUTOR_OK");
    }
}
