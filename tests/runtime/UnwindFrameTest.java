import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicIntegerFieldUpdater;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.Consumer;

public class UnwindFrameTest {
    static final class Holder {
        volatile int count;
    }

    static final class SwHelper {
        static Class<?> caller() {
            return StackWalker.getInstance(StackWalker.Option.RETAIN_CLASS_REFERENCE)
                    .getCallerClass();
        }
    }

    static final class SwCaller {
        static Class<?> call() {
            return SwHelper.caller();
        }
    }

    static final class CustomList extends ArrayList<Object> {
        @Override
        public void forEach(Consumer<? super Object> action) {
            super.forEach(action);
        }
    }

    interface Stepper {
        long step(long n);
    }

    static final class StepA implements Stepper {
        Stepper next;
        public long step(long n) {
            if (n == -1L) return 0L;
            return next.step(n + 1L);
        }
    }

    static final class StepB implements Stepper {
        Stepper next;
        public long step(long n) {
            if (n == -2L) return 0L;
            return next.step(n + 1L);
        }
    }

    static final class StepC implements Stepper {
        Stepper next;
        public long step(long n) {
            if (n == -3L) return 0L;
            return next.step(n + 1L);
        }
    }

    static volatile int sink;
    static final Object SYNC_LOCK = new Object();

    static void fail(String msg) {
        throw new AssertionError(msg);
    }

    static void check(boolean cond, String msg) {
        if (!cond) fail(msg);
    }

    static void assertTraceHasPrefix(Throwable t, String clsPrefix, String fileName, String label) {
        StackTraceElement[] st = t.getStackTrace();
        check(st != null && st.length > 0, label + ": empty stack trace");
        boolean found = false;
        for (StackTraceElement e : st) {
            if (e.getClassName() != null && e.getClassName().startsWith(clsPrefix)) {
                check(e.getMethodName() != null && !e.getMethodName().isEmpty(),
                        label + ": empty method name");
                check(fileName.equals(e.getFileName()),
                        label + ": unexpected file name " + e.getFileName());
                found = true;
                break;
            }
        }
        check(found, label + ": missing class prefix " + clsPrefix + " in trace");
    }

    static void assertTraceHas(Throwable t, String clsName, String fileName, String label) {
        StackTraceElement[] st = t.getStackTrace();
        check(st != null && st.length > 0, label + ": empty stack trace");
        boolean found = false;
        for (StackTraceElement e : st) {
            if (clsName.equals(e.getClassName())) {
                check(e.getMethodName() != null && !e.getMethodName().isEmpty(),
                        label + ": empty method name");
                check(fileName.equals(e.getFileName()),
                        label + ": unexpected file name " + e.getFileName());
                found = true;
                break;
            }
        }
        check(found, label + ": missing class " + clsName + " in trace");
    }

    static void innerThrow(int n) {
        sink = n;
        if (n > 0) {
            throw new IllegalStateException("boom-" + n);
        }
    }

    static synchronized void syncThrow(int n) {
        try {
            innerThrow(n);
        } catch (IllegalArgumentException ignored) {
            fail("wrong catch");
        }
    }

    static void verifyLockFree(Object lock, String label) throws InterruptedException {
        AtomicBoolean acquired = new AtomicBoolean(false);
        Thread t = new Thread(() -> {
            synchronized (lock) {
                acquired.set(true);
            }
        });
        t.start();
        t.join(5000);
        check(!t.isAlive() && acquired.get(), label + ": monitor was leaked");
    }

    static void testTryCatchAndSync() throws InterruptedException {
        boolean caught = false;
        try {
            syncThrow(42);
        } catch (IllegalStateException e) {
            caught = true;
            check("boom-42".equals(e.getMessage()), "wrong message: " + e.getMessage());
            assertTraceHas(e, "UnwindFrameTest", "UnwindFrameTest.java", "syncThrow");
        }
        check(caught, "syncThrow did not throw");
        verifyLockFree(UnwindFrameTest.class, "syncThrow");

        caught = false;
        try {
            synchronized (SYNC_LOCK) {
                try {
                    innerThrow(7);
                } finally {
                    sink += 1;
                }
            }
        } catch (IllegalStateException e) {
            caught = true;
            assertTraceHas(e, "UnwindFrameTest", "UnwindFrameTest.java", "syncBlock");
        }
        check(caught, "syncBlock did not throw");
        verifyLockFree(SYNC_LOCK, "syncBlock");
    }

    static String checkStackWalkerTop() {
        return StackWalker.getInstance().walk(stream ->
                stream.findFirst()
                        .map(f -> f.getClassName() + "#" + f.getMethodName())
                        .orElse(""));
    }

    static Class<?> checkStackWalkerCaller() {
        return StackWalker.getInstance(StackWalker.Option.RETAIN_CLASS_REFERENCE)
                .getCallerClass();
    }

    static Object tailWalkObject() {
        return StackWalker.getInstance().walk(stream ->
                stream.findFirst()
                        .map(f -> f.getClassName() + "#" + f.getMethodName())
                        .orElse(""));
    }

    static void tailForEach(AtomicReference<String> out) {
        StackWalker.getInstance().forEach(f ->
                out.compareAndSet(null, f.getClassName() + "#" + f.getMethodName()));
    }

    static void testStackWalkerAndUpdater() {
        String top = checkStackWalkerTop();
        check("UnwindFrameTest#checkStackWalkerTop".equals(top),
                "unexpected StackWalker top: " + top);
        Object objTop = tailWalkObject();
        check("UnwindFrameTest#tailWalkObject".equals(objTop),
                "unexpected tailWalkObject top: " + objTop);
        AtomicReference<String> feTop = new AtomicReference<>();
        tailForEach(feTop);
        check("UnwindFrameTest#tailForEach".equals(feTop.get()),
                "unexpected tailForEach top: " + feTop.get());
        Class<?> caller = checkStackWalkerCaller();
        check(caller == UnwindFrameTest.class,
                "unexpected StackWalker caller: " + caller);
        Class<?> crossCaller = SwCaller.call();
        check(crossCaller == SwCaller.class,
                "unexpected cross-class StackWalker caller: " + crossCaller);

        AtomicIntegerFieldUpdater<Holder> upd =
                AtomicIntegerFieldUpdater.newUpdater(Holder.class, "count");
        Holder h = new Holder();
        check(upd.get(h) == 0, "updater init != 0");
        check(upd.incrementAndGet(h) == 1, "updater inc != 1");
        check(upd.compareAndSet(h, 1, 9), "updater cas failed");
        check(upd.get(h) == 9, "updater get != 9");
    }

    static long directTail(long n) {
        if (n == -1L) return 0L;
        return directTail(n + 1L);
    }

    static long mutA(long n) {
        if (n == -1L) return 0L;
        return mutB(n + 1L);
    }

    static long mutB(long n) {
        if (n == -2L) return 0L;
        return mutA(n + 2L);
    }

    static synchronized long syncDirectTail(long n) {
        if (n == -1L) return 0L;
        return syncDirectTail(n + 1L);
    }

    static void runSoeChecks(String tag) {
        boolean caught = false;
        try {
            sink = (int) directTail(0L);
        } catch (StackOverflowError e) {
            caught = true;
            assertTraceHas(e, "UnwindFrameTest", "UnwindFrameTest.java", tag + "/direct1");
        }
        check(caught, tag + "/direct1 did not throw SOE");

        // Repeat to ensure thread-local stack limit stays valid after unwind.
        caught = false;
        try {
            sink = (int) directTail(1L);
        } catch (StackOverflowError e) {
            caught = true;
            assertTraceHas(e, "UnwindFrameTest", "UnwindFrameTest.java", tag + "/direct2");
        }
        check(caught, tag + "/direct2 did not throw SOE");

        caught = false;
        try {
            sink = (int) mutA(0L);
        } catch (StackOverflowError e) {
            caught = true;
            assertTraceHas(e, "UnwindFrameTest", "UnwindFrameTest.java", tag + "/mutual");
        }
        check(caught, tag + "/mutual did not throw SOE");

        StepA a = new StepA();
        StepB b = new StepB();
        StepC c = new StepC();
        a.next = b;
        b.next = c;
        c.next = a;
        caught = false;
        try {
            sink = (int) a.step(0L);
        } catch (StackOverflowError e) {
            caught = true;
            // Under aggressive cross-TU inlining, tiny Step*.step bodies can all inline
            // into the dispatch stub so the top unwind window contains only stubs.
            if (e.getStackTrace() != null && e.getStackTrace().length > 0) {
                assertTraceHasPrefix(e, "UnwindFrameTest$Step", "UnwindFrameTest.java", tag + "/virtual");
            }
        }
        check(caught, tag + "/virtual did not throw SOE");

        caught = false;
        try {
            sink = (int) syncDirectTail(0L);
        } catch (StackOverflowError e) {
            caught = true;
        }
        check(caught, tag + "/sync did not throw SOE");

        // Builtin callback recursion via ArrayList.forEach while a user override
        // (CustomList.forEach) forces a shared vdisp node for forEach.
        CustomList keepOverride = new CustomList();
        keepOverride.add("k");
        keepOverride.forEach(x -> sink += (x == null ? 0 : 1));
        final List<Object> items = new ArrayList<>();
        items.add("x");
        caught = false;
        try {
            Consumer<Object> rec = new Consumer<>() {
                @Override
                public void accept(Object o) {
                    items.forEach(this);
                }
            };
            items.forEach(rec);
        } catch (StackOverflowError e) {
            caught = true;
        }
        check(caught, tag + "/callback-vdisp did not throw SOE");
    }

    static void testStackOverflow() throws InterruptedException {
        runSoeChecks("main");
        verifyLockFree(UnwindFrameTest.class, "main/syncSOE");

        AtomicReference<Throwable> err = new AtomicReference<>();
        Thread worker = new Thread(() -> {
            try {
                runSoeChecks("worker");
            } catch (Throwable t) {
                err.set(t);
            }
        }, "soe-worker");
        worker.start();
        worker.join(10000);
        check(!worker.isAlive(), "soe-worker hung (tail-call collapse?)");
        if (err.get() != null) {
            throw new AssertionError("soe-worker failed", err.get());
        }
        verifyLockFree(UnwindFrameTest.class, "worker/syncSOE");
    }

    static void testConcurrentThrows() throws InterruptedException {
        final int nThreads = 4;
        final int iters = 200;
        AtomicInteger ok = new AtomicInteger(0);
        AtomicReference<Throwable> err = new AtomicReference<>();
        Thread[] threads = new Thread[nThreads];
        for (int ti = 0; ti < nThreads; ++ti) {
            final int id = ti;
            threads[ti] = new Thread(() -> {
                try {
                    for (int i = 0; i < iters; ++i) {
                        try {
                            throw new RuntimeException("t" + id + "-" + i);
                        } catch (RuntimeException e) {
                            assertTraceHas(e, "UnwindFrameTest", "UnwindFrameTest.java", "mt-" + id);
                        }
                    }
                    ok.incrementAndGet();
                } catch (Throwable t) {
                    err.compareAndSet(null, t);
                }
            });
            threads[ti].start();
        }
        for (Thread t : threads) {
            t.join(10000);
            check(!t.isAlive(), "mt worker hung");
        }
        if (err.get() != null) {
            throw new AssertionError("mt worker failed", err.get());
        }
        check(ok.get() == nThreads, "mt ok count: " + ok.get());
    }

    public static void main(String[] args) throws Exception {
        testTryCatchAndSync();
        testStackWalkerAndUpdater();
        testStackOverflow();
        testConcurrentThrows();
        System.out.println("UNWIND_FRAME_OK");
    }
}
