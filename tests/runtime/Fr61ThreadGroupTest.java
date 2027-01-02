import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

public class Fr61ThreadGroupTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    static final class SubThreadGroup extends ThreadGroup {
        int tag;

        SubThreadGroup(String name) {
            super(name);
            this.tag = 7;
        }

        SubThreadGroup(ThreadGroup parent, String name) {
            super(parent, name);
            this.tag = 9;
        }
    }

    public static void main(String[] args) throws Exception {
        // 1. Main thread group is non-null with name "main" and max priority 10.
        Thread mainThread = Thread.currentThread();
        ThreadGroup mainTg = mainThread.getThreadGroup();
        check(mainTg != null, "mainTg non-null");
        check("main".equals(mainTg.getName()), "mainTg name: " + mainTg.getName());
        check(mainTg.getMaxPriority() == Thread.MAX_PRIORITY, "mainTg maxPriority");
        check(!mainTg.isDestroyed(), "mainTg not destroyed");
        check(mainTg.activeCount() >= 1, "mainTg activeCount >= 1");
        check(mainTg instanceof Thread.UncaughtExceptionHandler, "implements UncaughtExceptionHandler");
        check(mainTg.toString().equals("java.lang.ThreadGroup[name=main,maxpri=10]"),
                "mainTg toString: " + mainTg.toString());

        // 2. Null parent throws NPE; null name is permitted.
        boolean npe = false;
        try {
            new ThreadGroup((ThreadGroup) null, "bad");
        } catch (NullPointerException expected) {
            npe = true;
        }
        check(npe, "null parent NPE");

        ThreadGroup nullName = new ThreadGroup((String) null);
        check(nullName.getName() == null, "null name allowed");
        check(nullName.getParent() == mainTg, "nullName parent is mainTg");

        // 3. Hierarchy: child -> grand, daemon inheritance, maxPriority clamping.
        ThreadGroup child = new ThreadGroup("child");
        check("child".equals(child.getName()), "child name");
        check(child.getParent() == mainTg, "child parent");
        check(!child.isDaemon(), "child default non-daemon");
        child.setDaemon(true);
        check(child.isDaemon(), "child setDaemon(true)");
        child.setMaxPriority(7);
        check(child.getMaxPriority() == 7, "child maxPriority 7");
        // Out-of-range values are ignored per OpenJDK spec.
        child.setMaxPriority(0);
        check(child.getMaxPriority() == 7, "child maxPriority ignores 0");
        child.setMaxPriority(11);
        check(child.getMaxPriority() == 7, "child maxPriority ignores 11");
        child.setMaxPriority(-5);
        check(child.getMaxPriority() == 7, "child maxPriority ignores -5");

        ThreadGroup grand = new ThreadGroup(child, "grand");
        check("grand".equals(grand.getName()), "grand name");
        check(grand.getParent() == child, "grand parent");
        check(grand.isDaemon(), "grand inherits daemon");
        check(grand.getMaxPriority() == 7, "grand inherits maxPriority 7");
        grand.setMaxPriority(9);
        check(grand.getMaxPriority() == 7, "grand clamped to parent 7");
        grand.setMaxPriority(4);
        check(grand.getMaxPriority() == 4, "grand lowered to 4");
        check(grand.toString().equals("java.lang.ThreadGroup[name=grand,maxpri=4]"),
                "grand toString: " + grand.toString());

        // parentOf checks
        check(mainTg.parentOf(mainTg), "parentOf self");
        check(mainTg.parentOf(child), "main parentOf child");
        check(mainTg.parentOf(grand), "main parentOf grand");
        check(child.parentOf(grand), "child parentOf grand");
        check(!grand.parentOf(child), "grand !parentOf child");
        check(!mainTg.parentOf(null), "main !parentOf null");

        // 4. Thread(ThreadGroup, ...) constructors, priority clamping, activeCount & enumerate.
        Thread tDef = new Thread();
        check(tDef.getThreadGroup() == mainTg, "default Thread group");
        Thread tNullG = new Thread((ThreadGroup) null, "null-g");
        check(tNullG.getThreadGroup() == mainTg && "null-g".equals(tNullG.getName()), "null group Thread");
        Thread tGs = new Thread(grand, "named-g");
        check(tGs.getThreadGroup() == grand && "named-g".equals(tGs.getName()), "Thread(TG, S)");
        check(tGs.getPriority() <= 4, "Thread priority clamped to grand max 4");
        tGs.setPriority(9);
        check(tGs.getPriority() == 4, "Thread.setPriority clamped to grand max 4");

        CountDownLatch started = new CountDownLatch(1);
        CountDownLatch release = new CountDownLatch(1);
        AtomicReference<ThreadGroup> seenTg = new AtomicReference<>();
        AtomicReference<ThreadGroup> nestedTg = new AtomicReference<>();
        Thread worker = new Thread(grand, new Runnable() {
            @Override
            public void run() {
                seenTg.set(Thread.currentThread().getThreadGroup());
                nestedTg.set(new Thread().getThreadGroup());
                started.countDown();
                try {
                    release.await(5, TimeUnit.SECONDS);
                } catch (InterruptedException ignored) {
                }
            }
        }, "worker-grand", 0L);
        check(worker.getThreadGroup() == grand, "worker group");
        check("worker-grand".equals(worker.getName()), "worker name");
        worker.start();
        check(started.await(5, TimeUnit.SECONDS), "worker started");
        check(seenTg.get() == grand, "worker currentThread group");
        check(nestedTg.get() == grand, "child Thread inherits worker group");
        check(grand.activeCount() >= 1, "grand activeCount >= 1");
        check(child.activeCount() >= 1, "child activeCount >= 1");
        check(mainTg.activeCount() >= 2, "mainTg activeCount >= 2");

        Thread[] bufGrand = new Thread[8];
        int ng = grand.enumerate(bufGrand);
        boolean foundInGrand = false;
        for (int i = 0; i < ng; i++) {
            if (bufGrand[i] == worker) foundInGrand = true;
        }
        check(foundInGrand, "worker enumerated in grand");

        Thread[] bufChildNonRec = new Thread[8];
        int ncNr = child.enumerate(bufChildNonRec, false);
        for (int i = 0; i < ncNr; i++) {
            check(bufChildNonRec[i] != worker, "worker not in non-recursive child enumerate");
        }
        Thread[] bufChildRec = new Thread[8];
        int ncR = child.enumerate(bufChildRec, true);
        boolean foundInChildRec = false;
        for (int i = 0; i < ncR; i++) {
            if (bufChildRec[i] == worker) foundInChildRec = true;
        }
        check(foundInChildRec, "worker in recursive child enumerate");

        Thread[] zeroBuf = new Thread[0];
        check(mainTg.enumerate(zeroBuf) == 0, "zero-length enumerate returns 0");

        release.countDown();
        worker.join(5000);
        check(!worker.isAlive(), "worker joined");

        // Thread(ThreadGroup, Runnable) ctor
        final boolean[] ran = new boolean[] { false };
        Thread tGr = new Thread(child, new Runnable() {
            @Override
            public void run() { ran[0] = true; }
        });
        check(tGr.getThreadGroup() == child, "Thread(TG, R) group");
        tGr.start();
        tGr.join(5000);
        check(ran[0], "Thread(TG, R) ran");

        // 5. Subclass safety + GC retention.
        SubThreadGroup sub = new SubThreadGroup("sub-" + args.length);
        SubThreadGroup sub2 = new SubThreadGroup(sub, "sub2-" + args.length);
        sub.setMaxPriority(6);
        sub.setDaemon(true);
        sub2.setMaxPriority(9);
        Object sink = null;
        for (int i = 0; i < 2000; i++) {
            sink = new byte[256];
        }
        check(sink != null, "sink");
        System.gc();
        check(("sub-" + args.length).equals(sub.getName()), "sub name after GC");
        check(sub.getParent() == mainTg, "sub parent after GC");
        check(sub.getMaxPriority() == 6 && sub.isDaemon() && sub.tag == 7, "sub fields after GC");
        check(("sub2-" + args.length).equals(sub2.getName()) && sub2.getParent() == sub
                && sub2.getMaxPriority() == 6 && sub2.tag == 9, "sub2 fields after GC");
        check(sub.parentOf(sub2), "sub parentOf sub2");
        check(sub.toString().endsWith("[name=sub-" + args.length + ",maxpri=6]"),
                "sub toString: " + sub.toString());

        Thread tSub = new Thread(sub, "sub-t");
        check(tSub.getThreadGroup() == sub && tSub.getPriority() <= 6, "Thread in SubThreadGroup");

        System.out.println("FR61_THREAD_GROUP_OK");
    }
}
