import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;
import java.util.function.Supplier;

// Multi-threaded STW GC stress test for inline TLS allocation of 24/32/40/48-byte
// plain objects (bump_cur fast path, post-GC recycled free_head pop, defer_depth
// under concurrent GC signals, tail zero-initialization, monitor/hashCode, and
// invoke preserve_mostcc slow paths inside try/catch blocks).
public class Fr8InlineAllocTest {
    static final class Obj24 {
    }

    static final class Obj32Ref {
        Obj32Ref next;
        Obj32Ref(Obj32Ref n) {
            if (this.next != null) throw new AssertionError("Obj32Ref dirty next");
            this.next = n;
        }
    }

    static final class Obj32Int {
        int a;
        int b;
        Obj32Int(int x, int y) {
            if (this.a != 0 || this.b != 0) throw new AssertionError("Obj32Int dirty");
            this.a = x;
            this.b = y;
        }
    }

    static final class Obj40 {
        long tag;
        Obj40 next;
        Obj40(long t, Obj40 n) {
            if (this.tag != 0L || this.next != null) throw new AssertionError("Obj40 dirty");
            this.tag = t;
            this.next = n;
        }
    }

    static final class Obj44 {
        long tag;
        Object ref;
        int code;
        Obj44(long t, Object r, int c) {
            if (this.tag != 0L || this.ref != null || this.code != 0) {
                throw new AssertionError("Obj44 dirty");
            }
            this.tag = t;
            this.ref = r;
            this.code = c;
        }
    }

    static final class Obj48 {
        long tag;
        Obj48 next;
        Object extra;
        Obj48(long t, Obj48 n, Object e) {
            if (this.tag != 0L || this.next != null || this.extra != null) {
                throw new AssertionError("Obj48 dirty");
            }
            this.tag = t;
            this.next = n;
            this.extra = e;
        }
    }

    private static final int THREADS = 8;
    private static final int PHASES = 12;
    private static final int ITERS_PER_PHASE = 6000;
    private static final int KEEP_PER_THREAD = 64;

    // Escape sinks so escape analysis keeps these allocations on the heap.
    static volatile Object sink;
    static final Object[][] retained = new Object[THREADS][KEEP_PER_THREAD * 4];
    static volatile int monitorAccum;
    static final AtomicInteger failures = new AtomicInteger();
    static final AtomicLong checksum = new AtomicLong();
    static final AtomicBoolean stopGc = new AtomicBoolean();
    static final AtomicInteger gcRuns = new AtomicInteger();
    static final AtomicInteger ready = new AtomicInteger();

    static Obj48 allocInTryCatch(long tag, Obj48 prev, Object extra, boolean shouldThrow) {
        try {
            Obj48 o = new Obj48(tag, prev, extra);
            if (shouldThrow) {
                throw new RuntimeException("expected");
            }
            return o;
        } catch (RuntimeException e) {
            return new Obj48(tag ^ 0x55L, prev, extra);
        }
    }

    static void checkRetained(int tid, int phase) {
        Object[] slot = retained[tid];
        for (int k = 0; k < KEEP_PER_THREAD; k++) {
            long expect = ((long) tid << 32) ^ ((long) phase << 16) ^ (long) k ^ 0x135724689abcdef0L;
            Obj32Int i32 = (Obj32Int) slot[k];
            if (i32.a != (int) expect || i32.b != (int) (expect >>> 32)) {
                throw new AssertionError("Obj32Int corrupted t=" + tid + " p=" + phase + " k=" + k);
            }
            Obj40 o40 = (Obj40) slot[KEEP_PER_THREAD + k];
            if (o40.tag != expect || !(o40.next instanceof Obj40)) {
                throw new AssertionError("Obj40 corrupted t=" + tid + " p=" + phase + " k=" + k);
            }
            if (o40.next.tag != ~expect) {
                throw new AssertionError("Obj40.next corrupted t=" + tid + " p=" + phase + " k=" + k);
            }
            Obj44 o44 = (Obj44) slot[KEEP_PER_THREAD * 2 + k];
            if (o44.tag != expect || o44.code != (k * 31 + tid) || o44.ref != i32) {
                throw new AssertionError("Obj44 corrupted t=" + tid + " p=" + phase + " k=" + k);
            }
            Obj48 o48 = (Obj48) slot[KEEP_PER_THREAD * 3 + k];
            if (o48.tag != expect || o48.extra != o40 || o48.next == null || o48.next.tag != (expect ^ 0x55L)) {
                throw new AssertionError("Obj48 corrupted t=" + tid + " p=" + phase + " k=" + k);
            }
        }
    }

    static void runWorker(int tid) {
        Supplier<Obj24> s24 = Obj24::new;
        Object[] ring = new Object[128];
        Object[] slot = retained[tid];
        long local = 0L;

        // Build initial retained graph (also survives all subsequent STW GCs).
        for (int k = 0; k < KEEP_PER_THREAD; k++) {
            long expect = ((long) tid << 32) ^ (long) k ^ 0x135724689abcdef0L;
            Obj32Int i32 = new Obj32Int((int) expect, (int) (expect >>> 32));
            Obj40 tail40 = new Obj40(~expect, null);
            Obj40 o40 = new Obj40(expect, tail40);
            Obj44 o44 = new Obj44(expect, i32, k * 31 + tid);
            Obj48 tail48 = allocInTryCatch(expect, null, null, true);
            Obj48 o48 = allocInTryCatch(expect, tail48, o40, false);
            slot[k] = i32;
            slot[KEEP_PER_THREAD + k] = o40;
            slot[KEEP_PER_THREAD * 2 + k] = o44;
            slot[KEEP_PER_THREAD * 3 + k] = o48;
        }
        ready.incrementAndGet();

        for (int p = 0; p < PHASES; p++) {
            // Allocate heavily with alternating short-lived garbage (exercises free_head
            // after sweep) and surviving ring entries (exercises mixed live/dead slabs).
            Obj32Ref head32 = null;
            for (int i = 0; i < ITERS_PER_PHASE; i++) {
                long v = ((long) tid << 40) | ((long) p << 20) | (long) i;
                Obj24 a = ((i & 7) == 0) ? s24.get() : new Obj24();
                Obj32Ref b = new Obj32Ref((i & 1) == 0 ? head32 : null);
                Obj32Int c = new Obj32Int(i ^ 0x5a5a5a5a, tid + p);
                Obj40 d = new Obj40(v ^ 0x0f0f0f0f0f0f0f0fL, null);
                Obj44 e = new Obj44(~v, a, i);
                boolean doThrow = (i & 1023) == 0;
                Obj48 f = allocInTryCatch(v, null, d, doThrow);

                if (a.getClass() != Obj24.class) throw new AssertionError("bad Obj24 class");
                if (c.a != (i ^ 0x5a5a5a5a) || c.b != tid + p) throw new AssertionError("bad Obj32Int");
                if (d.tag != (v ^ 0x0f0f0f0f0f0f0f0fL)) throw new AssertionError("bad Obj40");
                if (e.ref != a || e.code != i) throw new AssertionError("bad Obj44");
                long expectF = doThrow ? (v ^ 0x55L) : v;
                if (f.tag != expectF || f.extra != d) throw new AssertionError("bad Obj48");

                int ridx = i & 127;
                ring[ridx] = ((i & 3) == 0) ? f : ((i & 3) == 1) ? e : ((i & 3) == 2) ? d : b;
                if ((i & 31) == 0) {
                    head32 = b;
                    sink = c;
                    sink = a;
                }
                if ((i & 511) == 0) {
                    int ha = System.identityHashCode(a);
                    int hf = System.identityHashCode(f);
                    if (ha != System.identityHashCode(a) || hf != System.identityHashCode(f)) {
                        throw new AssertionError("unstable identityHashCode");
                    }
                    local += 2L;
                    synchronized (f) {
                        monitorAccum += 1;
                    }
                }
                local += (long) (c.a & 0xff) + (expectF & 0xffL) + (long) (e.code & 0xff);
            }
            // Drop half of ring so recycled slabs contain fragmented free runs.
            for (int r = 0; r < ring.length; r += 2) {
                ring[r] = null;
            }
            sink = ring[1];
            checkRetained(tid, p);

            // Refresh retained graph for next phase.
            int nextP = p + 1;
            for (int k = 0; k < KEEP_PER_THREAD; k++) {
                long expect = ((long) tid << 32) ^ ((long) nextP << 16) ^ (long) k ^ 0x135724689abcdef0L;
                Obj32Int i32 = new Obj32Int((int) expect, (int) (expect >>> 32));
                Obj40 tail40 = new Obj40(~expect, null);
                Obj40 o40 = new Obj40(expect, tail40);
                Obj44 o44 = new Obj44(expect, i32, k * 31 + tid);
                Obj48 tail48 = allocInTryCatch(expect, null, null, true);
                Obj48 o48 = allocInTryCatch(expect, tail48, o40, false);
                slot[k] = i32;
                slot[KEEP_PER_THREAD + k] = o40;
                slot[KEEP_PER_THREAD * 2 + k] = o44;
                slot[KEEP_PER_THREAD * 3 + k] = o48;
            }
            if (tid == 0) {
                System.gc();
                gcRuns.incrementAndGet();
            }
            checkRetained(tid, nextP);
        }
        checksum.addAndGet(local);
    }

    public static void main(String[] args) throws Exception {
        Thread[] workers = new Thread[THREADS];
        for (int t = 0; t < THREADS; t++) {
            final int tid = t;
            workers[t] = new Thread(() -> {
                try {
                    runWorker(tid);
                } catch (Throwable ex) {
                    failures.incrementAndGet();
                    ex.printStackTrace();
                }
            }, "fr8-alloc-" + t);
            workers[t].start();
        }

        // Trigger concurrent STW GC cycles while workers allocate so signal
        // suspension exercises defer_depth mid-fast-path and recycles dirty slabs.
        Thread gcThread = new Thread(() -> {
            while (!stopGc.get() || gcRuns.get() < 24) {
                System.gc();
                gcRuns.incrementAndGet();
                if (stopGc.get() && gcRuns.get() >= 24) break;
                try {
                    Thread.sleep(2);
                } catch (InterruptedException ignored) {
                    break;
                }
            }
        }, "fr8-gc");
        while (ready.get() < THREADS && failures.get() == 0) {
            Thread.yield();
        }
        gcThread.start();

        for (Thread w : workers) {
            w.join();
        }
        stopGc.set(true);
        gcThread.join();

        for (int t = 0; t < THREADS; t++) {
            checkRetained(t, PHASES);
        }
        if (failures.get() != 0) {
            throw new AssertionError("worker failures=" + failures.get());
        }
        if (gcRuns.get() < 24) {
            throw new AssertionError("too few gc runs=" + gcRuns.get());
        }
        System.out.println("FR8_INLINE_ALLOC_OK " + checksum.get());
    }
}
