import java.io.BufferedReader;
import java.io.FileReader;
import java.lang.ref.WeakReference;
import java.util.ArrayList;
import java.util.List;

// Regression test verifying explicit System.gc() (and --mcj-gc-trim /
// --mcj-gc-max-heap) returns empty 64 KiB STW slabs via MADV_DONTNEED even in
// partially-pinned arenas, releases fully-empty secondary arenas, trims
// malloc-backed medium arrays, and safely reuses decommitted slabs afterward.
public final class Fr49ArenaTrimTest {
    private static final class Anchor {
        final int id;
        final byte[] tag;

        Anchor(int id) {
            this.id = id;
            this.tag = new byte[16];
            this.tag[0] = (byte) (id & 0x7f);
        }
    }

    private static volatile List<byte[]> sink;
    private static volatile List<Anchor> anchors;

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

    private static void checkRuntimeStats() {
        Runtime rt = Runtime.getRuntime();
        long tot = rt.totalMemory();
        long free = rt.freeMemory();
        long max = rt.maxMemory();
        check(tot > 0, "totalMemory > 0");
        check(free >= 0 && free <= tot, "0 <= freeMemory <= totalMemory");
        check(max >= tot, "maxMemory >= totalMemory");
    }

    private static void allocatePinnedSpike(int rounds) {
        List<byte[]> junk = new ArrayList<>();
        List<Anchor> keep = new ArrayList<>();
        for (int r = 0; r < rounds; r++) {
            // Mix small slab-backed arrays (2 KiB) with medium calloc-backed (20 KiB)
            // and large mmap-backed (256 KiB) arrays, pinning one anchor per ~1 MiB so
            // secondary arenas stay partially pinned and require MADV_DONTNEED.
            for (int i = 0; i < 400; i++) {
                byte[] b = new byte[2048];
                b[0] = (byte) (r + i);
                b[2047] = (byte) (i ^ 0x5a);
                junk.add(b);
            }
            for (int i = 0; i < 16; i++) {
                byte[] m = new byte[20480];
                m[0] = (byte) r;
                m[20479] = (byte) i;
                junk.add(m);
            }
            byte[] lg = new byte[262144];
            lg[0] = (byte) r;
            lg[262143] = 42;
            junk.add(lg);
            keep.add(new Anchor(r));
        }
        sink = junk;
        anchors = keep;
    }

    private static void allocateUnpinnedSpike(int count2k) {
        List<byte[]> junk = new ArrayList<>(count2k);
        for (int i = 0; i < count2k; i++) {
            byte[] b = new byte[2048];
            b[0] = (byte) i;
            b[2047] = (byte) (i + 1);
            junk.add(b);
        }
        sink = junk;
    }

    private static void clearStackAndGc() {
        sink = null;
        int acc = 0;
        for (int i = 0; i < 64; i++) acc ^= i * 31;
        if (acc == 0x12345678) System.out.println(acc);
        System.gc();
        System.gc();
    }

    private static volatile WeakReference<byte[]> probeRef;

    private static boolean isGcActive() {
        probeRef = null;
        Thread t = new Thread(() -> {
            byte[] b = new byte[4096];
            b[0] = 7;
            probeRef = new WeakReference<>(b);
        });
        t.start();
        try {
            t.join();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
        clearStackAndGc();
        WeakReference<byte[]> p = probeRef;
        probeRef = null;
        return p != null && p.get() == null;
    }

    private static int fillDeepStack(int depth, int limit, List<WeakReference<byte[]>> refs) {
        if (depth >= limit) {
            return depth;
        }
        byte[] payload = new byte[1024];
        payload[0] = (byte) depth;
        payload[1023] = (byte) (depth ^ 0x3c);
        refs.add(new WeakReference<>(payload));
        int sub = fillDeepStack(depth + 1, limit, refs);
        return sub + (payload[0] & 0xff) + (payload[1023] & 0xff);
    }

    // Regression for gc_collect_impl inlining its large uninitialized stack frame
    // into gc_collect_trampoline above scan_low, which conservatively pinned dead
    // pointers from deep returned call frames across System.gc().
    private static void testDeepStackNotPinned(boolean verbose) {
        if (!isGcActive()) {
            return; // --gc=none
        }
        final int depth = 64;
        List<WeakReference<byte[]>> refs = new ArrayList<>(depth);
        int checksum = fillDeepStack(0, depth, refs);
        if (checksum == 0x7fffffff) System.out.println(checksum);
        System.gc();
        int alive = 0;
        // Skip frame 0 in case aggressive inlining peels the first recursive iteration
        // into the caller's live register/spill frame; frames 1..depth-1 live strictly
        // below this frame in the region gc_collect_trampoline previously scanned.
        for (int i = 1; i < refs.size(); i++) {
            if (refs.get(i).get() != null) alive++;
        }
        if (verbose) {
            System.out.println("DEEP_STACK_ALIVE=" + alive + "/" + (depth - 1));
        }
        check(alive == 0, "stale stack frame pinned dead objects: " + alive + "/" + (depth - 1));
    }

    public static void main(String[] args) {
        boolean assertRssDrop = false;
        boolean verbose = false;
        for (String a : args) {
            if ("--assert-rss-drop".equals(a)) assertRssDrop = true;
            else if ("--verbose".equals(a)) verbose = true;
            else check(false, "unexpected arg (runtime GC flags must be stripped): " + a);
        }

        checkRuntimeStats();
        Runtime rt = Runtime.getRuntime();
        int rounds = assertRssDrop ? 80 : 12;

        // 1. Partially-pinned spike (~110 MiB when assertRssDrop=true).
        allocatePinnedSpike(rounds);
        long peakTot = rt.totalMemory();
        long peakRss = readVmRssKb();
        clearStackAndGc();
        long afterTot = rt.totalMemory();
        long afterRss = readVmRssKb();

        if (verbose) {
            System.out.println("RSS_KB peak=" + peakRss + " after=" + afterRss
                    + " tot_MB peak=" + (peakTot >> 20) + " after=" + (afterTot >> 20));
        }
        if (assertRssDrop && peakRss > 0 && afterRss > 0) {
            check(afterRss < (peakRss * 45L) / 100L,
                    "expected VmRSS drop >55%: peak=" + peakRss + " after=" + afterRss);
            check(afterTot < (peakTot * 50L) / 100L,
                    "expected totalMemory drop >50%: peak=" + peakTot + " after=" + afterTot);
        }

        // Verify all surviving anchors are intact.
        List<Anchor> keep = anchors;
        check(keep != null && keep.size() == rounds, "anchor count");
        for (int r = 0; r < rounds; r++) {
            Anchor a = keep.get(r);
            check(a.id == r && a.tag[0] == (byte) (r & 0x7f), "anchor integrity at " + r);
        }

        // 2. Unpinned spike + re-allocation across previously decommitted slabs.
        allocateUnpinnedSpike(assertRssDrop ? 32000 : 4000);
        long peak2Rss = readVmRssKb();
        clearStackAndGc();
        long after2Rss = readVmRssKb();
        if (verbose) {
            System.out.println("RSS2_KB peak=" + peak2Rss + " after=" + after2Rss);
        }
        if (assertRssDrop && peak2Rss > 0 && after2Rss > 0) {
            check(after2Rss < (peak2Rss * 45L) / 100L,
                    "expected second VmRSS drop >55%: peak=" + peak2Rss + " after=" + after2Rss);
        }

        // Verify fresh allocations on reused/decommitted slabs are zero-initialized.
        for (int i = 0; i < 2000; i++) {
            byte[] b = new byte[2048];
            check(b[0] == 0 && b[1024] == 0 && b[2047] == 0, "fresh array zeroed");
        }
        testDeepStackNotPinned(verbose);
        checkRuntimeStats();
        anchors = null;
        System.out.println("FR49_ARENA_TRIM_OK");
    }
}
