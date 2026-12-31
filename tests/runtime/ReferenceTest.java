import java.lang.ref.PhantomReference;
import java.lang.ref.Reference;
import java.lang.ref.ReferenceQueue;
import java.lang.ref.SoftReference;
import java.lang.ref.WeakReference;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;

// Regression tests for MCJ_BK_REF (subclassed Reference layout & tracing),
// real ReferenceQueue (poll/remove/remove(timeout)/blocking/interrupt/idempotency),
// and pressure-gated SoftReference clearing (with transitive re-marking).
@SuppressWarnings("deprecation")
public final class ReferenceTest {
    private static volatile Object sink;

    private static void check(boolean cond, String msg) {
        if (!cond) {
            throw new AssertionError("FAIL: " + msg);
        }
    }

    private static final class Node {
        final int value;
        final String text;
        Node(int value, String text) {
            this.value = value;
            this.text = text;
        }
    }

    private static final class Payload {
        final int id;
        final Node child;
        final byte[] pad;
        Payload(int id, int childVal) {
            this.id = id;
            this.child = new Node(childVal, "node-" + childVal);
            this.pad = new byte[128];
            this.pad[0] = (byte) id;
        }
    }

    // Subclass with ONLY primitive fields (ref_offsets == nullptr in AOT metadata).
    private static final class PrimOnlyWeak extends WeakReference<Payload> {
        int a;
        long b;
        double c;
        boolean d;
        PrimOnlyWeak(Payload p, ReferenceQueue<Payload> q, int a, long b, double c, boolean d) {
            super(p, q);
            this.a = a;
            this.b = b;
            this.c = c;
            this.d = d;
        }
    }

    private static class RichWeak extends WeakReference<Payload> {
        long tag;
        int seq;
        short s;
        byte by;
        String label;
        Payload strongSibling;
        RichWeak(Payload p, ReferenceQueue<Payload> q, long tag, int seq, String label, Payload sibling) {
            super(p, q);
            this.tag = tag;
            this.seq = seq;
            this.s = (short) -12345;
            this.by = (byte) 0x5A;
            this.label = label;
            this.strongSibling = sibling;
        }
        Object getViaSuper() {
            return super.get();
        }
    }

    private static final class DeepWeak extends RichWeak {
        long extra;
        String extraLabel;
        DeepWeak(Payload p, ReferenceQueue<Payload> q, long tag, int seq, String label, Payload sibling, long extra, String extraLabel) {
            super(p, q, tag, seq, label, sibling);
            this.extra = extra;
            this.extraLabel = extraLabel;
        }
    }

    private static final class RichSoft extends SoftReference<Payload> {
        long tag;
        int seq;
        String label;
        RichSoft(Payload p, ReferenceQueue<Payload> q, long tag, int seq, String label) {
            super(p, q);
            this.tag = tag;
            this.seq = seq;
            this.label = label;
        }
        Object getViaSuper() {
            return super.get();
        }
    }

    private static final class RichPhantom extends PhantomReference<Payload> {
        long tag;
        int seq;
        String label;
        RichPhantom(Payload p, ReferenceQueue<Payload> q, long tag, int seq, String label) {
            super(p, q);
            this.tag = tag;
            this.seq = seq;
            this.label = label;
        }
        Object getViaSuper() {
            return super.get();
        }
    }

    private static final class CloneableWeak extends WeakReference<Payload> implements Cloneable {
        long tag = 0xDEADBEEFCAFEBABEL;
        CloneableWeak(Payload p) {
            super(p);
        }
        Object tryClone() throws CloneNotSupportedException {
            return super.clone();
        }
    }

    // Separate frame helpers prevent conservative stack scanning from retaining referents.
    private static int scrubStack(int depth) {
        if (depth <= 0) return 1;
        long a = depth * 17L, b = depth * 31L, c = depth * 47L, d = depth * 61L;
        return scrubStack(depth - 1) + (int) ((a ^ b ^ c ^ d) & 1L);
    }

    private static void forceGcAndScrub() {
        sink = scrubStack(64);
        sink = null;
        System.gc();
        sink = scrubStack(64);
        sink = null;
    }

    private static void allocGarbage(int count, int bytesEach) {
        for (int i = 0; i < count; i++) {
            byte[] arr = new byte[bytesEach];
            arr[0] = (byte) i;
            sink = arr;
        }
        sink = null;
    }

    private static WeakReference<Payload> makeDirectWeak(int id, ReferenceQueue<Payload> q) {
        return q == null ? new WeakReference<>(new Payload(id, id * 10))
                         : new WeakReference<>(new Payload(id, id * 10), q);
    }

    private static PrimOnlyWeak makePrimWeak(int id, ReferenceQueue<Payload> q) {
        return new PrimOnlyWeak(new Payload(id, id * 10), q,
                0x13572468, 0x1122334455667788L, 3.141592653589793, true);
    }

    private static RichWeak makeRichWeak(int id, ReferenceQueue<Payload> q) {
        return new RichWeak(new Payload(id, id * 10), q,
                0x2233445566778899L, id, new String("rich-" + id), new Payload(900 + id, (900 + id) * 10));
    }

    private static RichWeak makeSelfStrongWeak(int id, ReferenceQueue<Payload> q) {
        Payload p = new Payload(id, id * 10);
        return new RichWeak(p, q, 0x33445566778899AAL, id, new String("self-" + id), p);
    }

    private static DeepWeak makeDeepWeak(int id, ReferenceQueue<Payload> q) {
        return new DeepWeak(new Payload(id, id * 10), q,
                0x445566778899AABBL, id, new String("deep-" + id), new Payload(800 + id, (800 + id) * 10),
                0x7766554433221100L, new String("extra-" + id));
    }

    private static RichPhantom makeRichPhantom(int id, ReferenceQueue<Payload> q) {
        return new RichPhantom(new Payload(id, id * 10), q,
                0x5566778899AABBCCL, id, new String("phantom-" + id));
    }

    private static SoftReference<Payload> makeDirectSoft(int id, ReferenceQueue<Payload> q) {
        return new SoftReference<>(new Payload(id, id * 10), q);
    }

    private static RichSoft makeRichSoft(int id, ReferenceQueue<Payload> q) {
        return new RichSoft(new Payload(id, id * 10), q,
                0x66778899AABBCCDDL, id, new String("soft-" + id));
    }

    private static void enqueueUnheldRichWeak(ReferenceQueue<Payload> q) {
        RichWeak rw = new RichWeak(new Payload(77, 770), q,
                0x0102030405060708L, 77, new String("unheld-77"), new Payload(977, 977 * 10));
        check(rw.enqueue(), "unheld rw.enqueue() should succeed");
    }

    private static void testSubclassLayoutAndFields(boolean expectGc) {
        ReferenceQueue<Payload> q = new ReferenceQueue<>();
        Payload live = new Payload(1, 11);
        Payload other = new Payload(2, 22);

        // Batch allocate adjacent subclass instances to detect any OOB writes across slab slots.
        List<RichWeak> batch = new ArrayList<>();
        for (int i = 0; i < 128; i++) {
            Payload sib = new Payload(1000 + i, 2000 + i);
            RichWeak rw = new RichWeak(live, q, 0x100000000L + i, i, new String("b-" + i), sib);
            batch.add(rw);
        }
        for (int i = 0; i < 128; i++) {
            RichWeak rw = batch.get(i);
            check(rw.get() == live, "batch rw.get corrupted at " + i);
            check(rw.getViaSuper() == live, "batch rw.getViaSuper corrupted at " + i);
            check(rw.refersTo(live), "batch rw.refersTo(live) false at " + i);
            check(!rw.refersTo(other), "batch rw.refersTo(other) true at " + i);
            check(rw.tag == 0x100000000L + i, "batch rw.tag corrupted at " + i);
            check(rw.seq == i, "batch rw.seq corrupted at " + i);
            check(rw.s == (short) -12345, "batch rw.s corrupted at " + i);
            check(rw.by == (byte) 0x5A, "batch rw.by corrupted at " + i);
            check(("b-" + i).equals(rw.label), "batch rw.label corrupted at " + i);
            check(rw.strongSibling != null && rw.strongSibling.id == 1000 + i, "batch rw.sibling corrupted at " + i);
            check(!rw.isEnqueued(), "batch rw unexpectedly enqueued at " + i);
        }

        // PhantomReference.get() always returns null (direct, subclass, via super, via Reference),
        // while refersTo() still observes the live referent.
        PhantomReference<Payload> dp = new PhantomReference<>(live, q);
        RichPhantom rp = new RichPhantom(live, q, 0xABCDEFL, 42, "rp-live");
        Reference<Payload> dpAsRef = dp;
        Reference<Payload> rpAsRef = rp;
        check(dp.get() == null, "direct PhantomReference.get() must be null");
        check(dpAsRef.get() == null, "direct PhantomReference as Reference.get() must be null");
        check(dp.refersTo(live), "direct PhantomReference.refersTo(live) must be true");
        check(!dp.refersTo(null), "direct PhantomReference.refersTo(null) must be false");
        check(rp.get() == null, "subclass PhantomReference.get() must be null");
        check(rp.getViaSuper() == null, "subclass PhantomReference.getViaSuper() must be null");
        check(rpAsRef.get() == null, "subclass PhantomReference as Reference.get() must be null");
        check(rp.refersTo(live), "subclass PhantomReference.refersTo(live) must be true");
        check(rp.tag == 0xABCDEFL && rp.seq == 42 && "rp-live".equals(rp.label), "rp fields corrupted");

        // SoftReference direct & subclass with live referent.
        RichSoft rsLive = new RichSoft(live, q, 0x55AA55AAL, 9, "rs-live");
        check(rsLive.get() == live && rsLive.getViaSuper() == live, "rsLive.get corrupted");
        check(rsLive.tag == 0x55AA55AAL && rsLive.seq == 9 && "rs-live".equals(rsLive.label), "rsLive fields corrupted");

        // Reference.clone() must throw CloneNotSupportedException even when implementing Cloneable.
        CloneableWeak cw = new CloneableWeak(live);
        boolean threwClone = false;
        try {
            cw.tryClone();
        } catch (CloneNotSupportedException expected) {
            threwClone = true;
        }
        check(threwClone, "Reference subclass super.clone() must throw CloneNotSupportedException");
        check(cw.get() == live && cw.tag == 0xDEADBEEFCAFEBABEL, "cw corrupted after clone failure");

        Reference.reachabilityFence(live);
        Reference.reachabilityFence(other);

        if (!expectGc) return;

        ReferenceQueue<Payload> gcq = new ReferenceQueue<>();
        WeakReference<Payload> dw = makeDirectWeak(10, gcq);
        PrimOnlyWeak pw = makePrimWeak(11, gcq);
        RichWeak rw = makeRichWeak(12, gcq);
        DeepWeak deep = makeDeepWeak(13, gcq);
        RichPhantom rph = makeRichPhantom(14, gcq);
        RichWeak selfStrong = makeSelfStrongWeak(15, gcq);
        WeakReference<Payload> clearedEarly = makeDirectWeak(16, gcq);
        clearedEarly.clear();
        WeakReference<Payload> noQueue = makeDirectWeak(17, null);
        WeakReference<Payload> nullRef = new WeakReference<>(null, gcq);

        Set<Reference<? extends Payload>> expected = new HashSet<>();
        expected.add(dw);
        expected.add(pw);
        expected.add(rw);
        expected.add(deep);
        expected.add(rph);

        Set<Reference<? extends Payload>> polled = new HashSet<>();
        for (int round = 0; round < 15; round++) {
            forceGcAndScrub();
            Reference<? extends Payload> r;
            while ((r = gcq.poll()) != null) {
                check(!r.isEnqueued(), "polled ref must report isEnqueued() == false");
                check(!r.enqueue(), "polled ref must not re-enqueue");
                polled.add(r);
            }
            if (polled.size() == expected.size() && noQueue.get() == null) break;
            allocGarbage(8, 256 * 1024);
        }

        check(dw.get() == null && dw.refersTo(null), "dw not cleared");
        check(pw.get() == null && pw.refersTo(null), "pw (prim-only subclass) not cleared");
        check(rw.get() == null && rw.refersTo(null), "rw not cleared");
        check(deep.get() == null && deep.refersTo(null), "deep not cleared");
        check(rph.get() == null && rph.refersTo(null), "rph not cleared");
        check(noQueue.get() == null && !noQueue.isEnqueued() && !noQueue.enqueue(), "noQueue bad state");
        check(polled.equals(expected), "gcq polled set mismatch: got " + polled.size() + " expected " + expected.size());
        check(gcq.poll() == null, "gcq should be empty after draining");
        check(!clearedEarly.isEnqueued(), "clearedEarly must not be enqueued");
        check(!nullRef.isEnqueued(), "nullRef must not be enqueued");

        // Subclass holding strong ref to its own referent must NOT be cleared.
        Payload selfGot = (Payload) selfStrong.get();
        check(selfGot != null && selfGot == selfStrong.strongSibling, "selfStrong cleared");
        check(selfGot.id == 15 && selfGot.child.value == 150, "selfStrong referent corrupted");

        // Verify all subclass user primitive and object fields survived GC intact.
        check(pw.a == 0x13572468 && pw.b == 0x1122334455667788L && pw.c == 3.141592653589793 && pw.d, "pw fields corrupted after GC");
        check(rw.tag == 0x2233445566778899L && rw.seq == 12 && rw.s == (short) -12345 && rw.by == (byte) 0x5A, "rw prims corrupted after GC");
        check("rich-12".equals(rw.label), "rw.label corrupted after GC");
        check(rw.strongSibling != null && rw.strongSibling.id == 912 && rw.strongSibling.child.value == 9120 && "node-9120".equals(rw.strongSibling.child.text),
                "rw.strongSibling corrupted after GC");
        check(deep.tag == 0x445566778899AABBL && deep.seq == 13 && "deep-13".equals(deep.label)
                && deep.strongSibling.id == 813 && deep.extra == 0x7766554433221100L && "extra-13".equals(deep.extraLabel),
                "deep fields corrupted after GC");
        check(rph.tag == 0x5566778899AABBCCL && rph.seq == 14 && "phantom-14".equals(rph.label), "rph fields corrupted after GC");

        // Enqueued ref stays strongly reachable from its ReferenceQueue until polled.
        ReferenceQueue<Payload> keepQ = new ReferenceQueue<>();
        enqueueUnheldRichWeak(keepQ);
        for (int i = 0; i < 4; i++) {
            allocGarbage(8, 256 * 1024);
            forceGcAndScrub();
        }
        Reference<? extends Payload> kept = keepQ.poll();
        check(kept instanceof RichWeak, "enqueued unheld ref missing or wrong type");
        RichWeak keptRw = (RichWeak) kept;
        check(keptRw.tag == 0x0102030405060708L && keptRw.seq == 77 && "unheld-77".equals(keptRw.label)
                && keptRw.strongSibling != null && keptRw.strongSibling.id == 977,
                "enqueued unheld ref fields corrupted");
        check(!keptRw.isEnqueued() && keepQ.poll() == null, "keepQ drain mismatch");
    }

    private static void testEnqueueIsEnqueuedAndClear() {
        Payload p = new Payload(5, 50);

        // No queue.
        WeakReference<Payload> w0 = new WeakReference<>(p);
        check(!w0.isEnqueued(), "w0 initially enqueued");
        check(!w0.enqueue(), "w0.enqueue() without queue must return false");
        check(w0.get() == null && w0.refersTo(null), "w0.enqueue() must clear referent");
        check(!w0.isEnqueued(), "w0 still must not be enqueued");

        // Null referent with queue.
        ReferenceQueue<Payload> q = new ReferenceQueue<>();
        WeakReference<Payload> wn = new WeakReference<>(null, q);
        check(wn.refersTo(null), "wn.refersTo(null) should be true");
        check(!wn.isEnqueued(), "wn initially enqueued");
        check(wn.enqueue(), "wn.enqueue() should succeed");
        check(wn.isEnqueued(), "wn should be enqueued");
        check(!wn.enqueue(), "wn second enqueue() should return false");
        check(q.poll() == wn, "wn poll mismatch");
        check(!wn.isEnqueued(), "wn should not be enqueued after poll");
        check(!wn.enqueue(), "wn enqueue() after poll should return false");
        check(q.poll() == null, "q should be empty");

        // Live referent with queue + FIFO order across 3 refs.
        WeakReference<Payload> w1 = new WeakReference<>(p, q);
        SoftReference<Payload> s1 = new SoftReference<>(p, q);
        PhantomReference<Payload> ph1 = new PhantomReference<>(p, q);
        check(w1.enqueue() && w1.get() == null && w1.isEnqueued(), "w1 enqueue failed");
        w1.clear();
        check(w1.isEnqueued(), "w1.clear() must not un-enqueue");
        check(s1.enqueue() && s1.get() == null && s1.isEnqueued(), "s1 enqueue failed");
        check(ph1.enqueue() && ph1.refersTo(null) && ph1.isEnqueued(), "ph1 enqueue failed");
        // ReferenceQueue spec does not mandate FIFO vs LIFO ordering (OpenJDK uses LIFO).
        Set<Reference<?>> got = new HashSet<>();
        for (int i = 0; i < 3; i++) {
            Reference<? extends Payload> r = q.poll();
            check(r != null, "expected 3 queued refs, got null at " + i);
            check(!r.isEnqueued(), "polled ref still reports isEnqueued()");
            check(got.add(r), "duplicate ref polled");
        }
        check(got.contains(w1) && got.contains(s1) && got.contains(ph1), "queued set mismatch");
        check(q.poll() == null, "queue empty mismatch");
        check(!w1.enqueue() && !s1.enqueue() && !ph1.enqueue(), "post-poll re-enqueue succeeded");

        Reference.reachabilityFence(p);
    }

    private static void testReferenceQueueBlockingAndTimeout(boolean expectGc) throws Exception {
        ReferenceQueue<Payload> q = new ReferenceQueue<>();
        check(q.poll() == null, "fresh queue poll != null");

        // Negative timeouts -> IllegalArgumentException.
        for (long bad : new long[]{-1L, -100L, Long.MIN_VALUE}) {
            boolean threw = false;
            try {
                q.remove(bad);
            } catch (IllegalArgumentException expected) {
                threw = true;
            }
            check(threw, "remove(" + bad + ") must throw IllegalArgumentException");
        }

        // Timed wait expiration on empty queue.
        long t0 = System.nanoTime();
        check(q.remove(50) == null, "remove(50) on empty queue should return null");
        long elapsedMs = (System.nanoTime() - t0) / 1_000_000L;
        check(elapsedMs >= 25, "remove(50) returned too early: " + elapsedMs + "ms");

        // Non-empty queue remove() returns immediately (even if pre-interrupted).
        Payload p = new Payload(6, 60);
        WeakReference<Payload> ready = new WeakReference<>(p, q);
        check(ready.enqueue(), "ready.enqueue failed");
        Thread.currentThread().interrupt();
        try {
            check(q.remove() == ready, "non-empty remove() mismatch");
        } finally {
            check(Thread.interrupted(), "interrupt flag should be preserved on non-empty poll/remove");
        }

        // Pre-interrupted remove() on empty queue throws InterruptedException.
        Thread.currentThread().interrupt();
        boolean preIntr = false;
        try {
            q.remove();
        } catch (InterruptedException expected) {
            preIntr = true;
        }
        check(preIntr, "pre-interrupted remove() on empty queue must throw InterruptedException");
        check(!Thread.currentThread().isInterrupted(), "interrupt flag must be cleared on InterruptedException");

        // Cross-thread wakeups for remove(), remove(0), remove(5000), and remove(Long.MAX_VALUE).
        long[] timeouts = new long[]{-999L, 0L, 5000L, Long.MAX_VALUE};
        for (long to : timeouts) {
            WeakReference<Payload> wr = new WeakReference<>(p, q);
            AtomicReference<Object> result = new AtomicReference<>();
            CountDownLatch started = new CountDownLatch(1);
            Thread waiter = new Thread(() -> {
                started.countDown();
                try {
                    Reference<? extends Payload> r = (to == -999L) ? q.remove() : q.remove(to);
                    result.set(r);
                } catch (Throwable t) {
                    result.set(t);
                }
            });
            waiter.start();
            started.await();
            Thread.sleep(30);
            check(wr.enqueue(), "cross-thread enqueue failed for timeout=" + to);
            waiter.join(5000);
            check(!waiter.isAlive(), "waiter hung for timeout=" + to);
            check(result.get() == wr, "waiter got wrong result for timeout=" + to + ": " + result.get());
            check(!wr.isEnqueued(), "wr still enqueued after remove");
        }

        // Interrupting a thread blocked in remove().
        AtomicBoolean sawIntr = new AtomicBoolean(false);
        CountDownLatch blockStarted = new CountDownLatch(1);
        Thread blocked = new Thread(() -> {
            blockStarted.countDown();
            try {
                q.remove();
            } catch (InterruptedException expected) {
                sawIntr.set(!Thread.currentThread().isInterrupted());
            }
        });
        blocked.start();
        blockStarted.await();
        Thread.sleep(40);
        blocked.interrupt();
        blocked.join(5000);
        check(!blocked.isAlive(), "blocked remove() thread did not exit on interrupt");
        check(sawIntr.get(), "blocked remove() did not observe InterruptedException");

        Reference.reachabilityFence(p);

        // Blocking remove() woken by actual GC clearing of a subclassed Reference.
        if (expectGc) {
            ReferenceQueue<Payload> gcq = new ReferenceQueue<>();
            RichWeak rw = makeRichWeak(20, gcq);
            AtomicReference<Object> got = new AtomicReference<>();
            CountDownLatch started = new CountDownLatch(1);
            Thread waiter = new Thread(() -> {
                started.countDown();
                try {
                    got.set(gcq.remove(5000));
                } catch (Throwable t) {
                    got.set(t);
                }
            });
            waiter.start();
            started.await();
            Thread.sleep(20);
            for (int i = 0; i < 15 && got.get() == null; i++) {
                forceGcAndScrub();
                allocGarbage(4, 256 * 1024);
                Thread.sleep(10);
            }
            waiter.join(5000);
            check(!waiter.isAlive(), "GC waiter hung");
            check(got.get() == rw, "GC waiter got wrong ref: " + got.get());
            check(rw.get() == null && "rich-20".equals(rw.label) && rw.strongSibling.id == 920,
                    "GC waiter rw fields corrupted");
        }
    }

    private static WeakReference<Node> childWeakOf(SoftReference<Payload> sr) {
        Payload p = (Payload) sr.get();
        check(p != null, "soft referent missing before childWeakOf");
        return new WeakReference<>(p.child);
    }

    private static void verifySoftSubgraph(SoftReference<Payload> sr, RichSoft ms, WeakReference<Node> wrChild) {
        Payload sp = (Payload) sr.get();
        check(sp != null, "direct SoftReference cleared unexpectedly on light GC");
        check(sp.id == 30 && sp.child != null && sp.child.value == 300 && "node-300".equals(sp.child.text),
                "direct SoftReference transitive subgraph corrupted");
        Payload mp = (Payload) ms.get();
        check(mp != null, "subclass SoftReference cleared unexpectedly on light GC");
        check(mp.id == 31 && mp.child != null && mp.child.value == 310, "subclass SoftReference subgraph corrupted");
        check(ms.tag == 0x66778899AABBCCDDL && ms.seq == 31 && "soft-31".equals(ms.label), "ms fields corrupted");
        check(wrChild.get() == sp.child, "weak ref to softly reachable child was cleared prematurely");
    }

    private static void testSoftReferencePressure(boolean isStw, boolean expectGc) {
        if (!expectGc) return;

        // Start from a clean GC baseline.
        forceGcAndScrub();

        ReferenceQueue<Payload> q = new ReferenceQueue<>();
        SoftReference<Payload> sr = makeDirectSoft(30, q);
        RichSoft ms = makeRichSoft(31, q);
        WeakReference<Node> wrChild = childWeakOf(sr);
        WeakReference<Payload> wr = makeDirectWeak(32, null);

        // Light non-forced GC pressure (only short-lived garbage, tiny live set).
        // Under STW with MCJ_GC_THRESHOLD_MB=8, 24 MiB of garbage triggers >= 3 normal cycles.
        allocGarbage(96, 256 * 1024);
        sink = scrubStack(64);
        sink = null;

        verifySoftSubgraph(sr, ms, wrChild);
        check(!sr.isEnqueued() && !ms.isEnqueued() && q.poll() == null, "soft refs enqueued on light GC");

        if (!isStw) {
            // Note: HotSpot does not guarantee clearing SoftReferences on System.gc() without OOM.
            return;
        }

        // WeakReference alongside must have been cleared by the normal non-forced GC cycles.
        for (int i = 0; i < 4 && wr.get() != null; i++) {
            allocGarbage(40, 256 * 1024);
            sink = scrubStack(64);
            sink = null;
        }
        check(wr.get() == null, "WeakReference not cleared by normal non-forced GC");
        verifySoftSubgraph(sr, ms, wrChild);

        // Forced GC (System.gc) clears and enqueues SoftReferences.
        forceGcAndScrub();
        check(sr.get() == null && sr.refersTo(null), "sr not cleared by forced System.gc()");
        check(ms.get() == null && ms.refersTo(null), "ms not cleared by forced System.gc()");
        check(wrChild.get() == null, "wrChild not cleared after sr cleared");
        Set<Reference<?>> drained = new HashSet<>();
        Reference<?> r;
        while ((r = q.poll()) != null) drained.add(r);
        check(drained.size() == 2 && drained.contains(sr) && drained.contains(ms),
                "soft refs not enqueued on forced System.gc()");
        check(ms.tag == 0x66778899AABBCCDDL && ms.seq == 31 && "soft-31".equals(ms.label),
                "ms fields corrupted after forced GC");

        // Non-forced memory pressure (NO System.gc()): with MCJ_GC_THRESHOLD_MB=8,
        // holding 7 MiB live (>= 75% of 8 MiB threshold) + allocating garbage clears SoftReferences.
        ReferenceQueue<Payload> q2 = new ReferenceQueue<>();
        SoftReference<Payload> sr2 = makeDirectSoft(40, q2);
        RichSoft ms2 = makeRichSoft(41, q2);
        byte[][] live = new byte[7][];
        for (int i = 0; i < live.length; i++) {
            live[i] = new byte[1024 * 1024];
            live[i][0] = (byte) (i + 1);
        }
        for (int i = 0; i < 40 && (sr2.get() != null || ms2.get() != null); i++) {
            allocGarbage(1, 512 * 1024);
        }
        check(live[0][0] == 1 && live[6][0] == 7, "live pressure buffer corrupted");
        check(sr2.get() == null && sr2.refersTo(null), "sr2 not cleared under non-forced memory pressure");
        check(ms2.get() == null && ms2.refersTo(null), "ms2 not cleared under non-forced memory pressure");
        Set<Reference<?>> drained2 = new HashSet<>();
        while ((r = q2.poll()) != null) drained2.add(r);
        check(drained2.size() == 2 && drained2.contains(sr2) && drained2.contains(ms2),
                "soft refs not enqueued under non-forced memory pressure");
        Reference.reachabilityFence(live);
    }

    public static void main(String[] args) throws Exception {
        String mode = "jvm";
        for (String a : args) {
            if (a.startsWith("--mode=")) {
                mode = a.substring("--mode=".length());
            }
        }
        boolean isStw = "stw".equals(mode);
        boolean expectGc = isStw || "jvm".equals(mode);

        testSubclassLayoutAndFields(expectGc);
        testEnqueueIsEnqueuedAndClear();
        testReferenceQueueBlockingAndTimeout(expectGc);
        testSoftReferencePressure(isStw, expectGc);
        System.out.println("REFERENCE_OK");
    }
}
