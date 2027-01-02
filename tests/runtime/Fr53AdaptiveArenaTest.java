import java.io.BufferedReader;
import java.io.FileReader;
import java.lang.ref.WeakReference;
import java.util.ArrayList;
import java.util.List;

// Regression test for adaptive STW arena sizing:
// - default starts small (100 MiB) without mapping secondary arenas on small jobs;
// - scales secondary arenas geometrically under sustained high live-set churn;
// - steps next-arena size back down and drops RSS after explicit System.gc();
// - respects --mcj-gc-max-heap, --mcj-gc-max-arena, --mcj-gc-arena=auto, and
//   explicit fixed --mcj-gc-arena=<size>, stripping all --mcj-gc-* CLI flags.
public final class Fr53AdaptiveArenaTest {
    private static final class Node {
        final int id;
        final byte[] payload;

        Node(int id, int size) {
            this.id = id;
            this.payload = new byte[size];
            this.payload[0] = (byte) (id & 0x7f);
            this.payload[size - 1] = (byte) ((id * 17) & 0x7f);
        }
    }

    private static volatile List<Node> liveKeep;
    private static volatile WeakReference<byte[]> probeRef;
    private static volatile int blackhole;

    private static void check(boolean cond, String msg) {
        if (!cond) {
            throw new AssertionError("FAIL: " + msg);
        }
    }

    private static long readVmRssKb() {
        try (BufferedReader br = new BufferedReader(new FileReader("/proc/self/status"))) {
            String line;
            while ((line = br.readLine()) != null) {
                if (line.startsWith("VmRSS:")) {
                    String[] parts = line.trim().split("\\s+");
                    return parts.length >= 2 ? Long.parseLong(parts[1]) : -1L;
                }
            }
        } catch (Exception ignored) {
        }
        return -1L;
    }

    private static boolean isGcActive() {
        probeRef = null;
        Thread t = new Thread(() -> {
            byte[] b = new byte[4096];
            b[0] = 11;
            probeRef = new WeakReference<>(b);
        });
        t.start();
        try {
            t.join();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
        System.gc();
        System.gc();
        WeakReference<byte[]> p = probeRef;
        probeRef = null;
        return p != null && p.get() == null;
    }

    private static void clearStackAndGc() {
        liveKeep = null;
        int acc = 0;
        for (int i = 0; i < 64; i++) acc ^= i * 31;
        if (acc == 0x12345678) System.out.println(acc);
        System.gc();
        System.gc();
    }

    private static void runChurn(int mb, int chunkBytes) {
        int count = (int) (((long) mb * 1024L * 1024L) / chunkBytes);
        int acc = 0;
        for (int i = 0; i < count; i++) {
            byte[] b = new byte[chunkBytes];
            b[0] = (byte) i;
            b[chunkBytes - 1] = (byte) (i ^ 0x55);
            acc += b[0] ^ b[chunkBytes - 1];
        }
        blackhole ^= acc;
    }

    private static void buildLiveSet(int liveMb, int objBytes) {
        int count = (int) (((long) liveMb * 1024L * 1024L) / objBytes);
        List<Node> keep = new ArrayList<>(count);
        for (int i = 0; i < count; i++) {
            keep.add(new Node(i, objBytes));
        }
        liveKeep = keep;
    }

    private static void verifyLiveSet() {
        List<Node> keep = liveKeep;
        check(keep != null && !keep.isEmpty(), "liveKeep missing");
        int step = Math.max(1, keep.size() / 64);
        for (int i = 0; i < keep.size(); i += step) {
            Node n = keep.get(i);
            check(n.id == i, "node id mismatch at " + i);
            check(n.payload[0] == (byte) (i & 0x7f), "node head mismatch at " + i);
            check(n.payload[n.payload.length - 1] == (byte) ((i * 17) & 0x7f),
                    "node tail mismatch at " + i);
        }
    }

    private static void runConcurrentBurst(int threads, int mbPerThread) throws Exception {
        Thread[] workers = new Thread[threads];
        final Throwable[] err = new Throwable[1];
        for (int t = 0; t < threads; t++) {
            final int tid = t;
            workers[t] = new Thread(() -> {
                try {
                    int n = (mbPerThread * 1024) / 2;
                    int acc = 0;
                    for (int i = 0; i < n; i++) {
                        byte[] b = new byte[2048];
                        b[0] = (byte) (tid + i);
                        acc += b[0];
                    }
                    blackhole ^= acc;
                } catch (Throwable ex) {
                    err[0] = ex;
                }
            });
            workers[t].start();
        }
        for (Thread w : workers) w.join();
        if (err[0] != null) throw new AssertionError("worker failed", err[0]);
    }

    public static void main(String[] args) throws Exception {
        String mode = "default";
        boolean assertRssDrop = false;
        boolean verbose = false;
        for (String a : args) {
            if ("--small".equals(a)) mode = "small";
            else if ("--heavy".equals(a)) mode = "heavy";
            else if ("--max-heap".equals(a)) mode = "max-heap";
            else if ("--assert-rss-drop".equals(a)) assertRssDrop = true;
            else if ("--verbose".equals(a)) verbose = true;
            else check(false, "unexpected arg (runtime GC flags must be stripped): " + a);
        }

        Runtime rt = Runtime.getRuntime();
        check(rt.totalMemory() > 0, "totalMemory > 0");
        check(rt.freeMemory() >= 0 && rt.freeMemory() <= rt.totalMemory(), "freeMemory range");
        check(rt.maxMemory() >= rt.totalMemory(), "maxMemory >= totalMemory");

        boolean gcActive = isGcActive();
        if ("small".equals(mode)) {
            buildLiveSet(8, 2048);
            runChurn(24, 2048);
            verifyLiveSet();
            liveKeep = null;
            System.out.println("FR53_ADAPTIVE_ARENA_OK");
            return;
        }

        if ("max-heap".equals(mode)) {
            buildLiveSet(gcActive ? 48 : 8, 2048);
            runChurn(gcActive ? 180 : 16, 2048);
            verifyLiveSet();
            clearStackAndGc();
            System.out.println("FR53_ADAPTIVE_ARENA_OK");
            return;
        }

        int liveMb;
        int churnMb;
        if ("heavy".equals(mode)) {
            liveMb = gcActive ? 360 : 16;
            churnMb = gcActive ? 1800 : 32;
        } else {
            // Default fast run (still exercises secondary arena growth, concurrent churn,
            // and post-System.gc() trim/step-down).
            liveMb = gcActive ? 140 : 12;
            churnMb = gcActive ? 420 : 24;
        }

        buildLiveSet(liveMb, 2048);
        runChurn(churnMb / 2, 2048);
        verifyLiveSet();
        runConcurrentBurst(4, gcActive ? 16 : 2);
        runChurn(churnMb / 2, 2048);
        verifyLiveSet();

        long peakRss = readVmRssKb();
        long peakTot = rt.totalMemory();

        clearStackAndGc();

        long afterRss = readVmRssKb();
        long afterTot = rt.totalMemory();

        if (verbose) {
            System.out.println("RSS_KB peak=" + peakRss + " after=" + afterRss
                    + " tot_MB peak=" + (peakTot >> 20) + " after=" + (afterTot >> 20));
        }

        if (assertRssDrop && gcActive && peakRss > 0 && afterRss > 0) {
            check(afterRss < (peakRss * 45L) / 100L,
                    "expected VmRSS drop >55%: peak=" + peakRss + " after=" + afterRss);
            check(afterTot < (peakTot * 50L) / 100L,
                    "expected totalMemory drop >50%: peak=" + peakTot + " after=" + afterTot);
        }

        // Follow-up small job after step-down must work cleanly on reused slabs.
        buildLiveSet(8, 2048);
        runChurn(16, 2048);
        verifyLiveSet();
        clearStackAndGc();

        System.out.println("FR53_ADAPTIVE_ARENA_OK");
    }
}
