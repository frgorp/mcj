/**
 * Self-contained allocation throughput & GC-stress benchmark for `mcj aot`.
 *
 * Modes:
 *   short  [iters]  - allocate `iters` short-lived small linked pairs (default: 2,000,000)
 *   medium [iters]  - allocate `iters` medium int[64] buffers (default: 500,000)
 *   stress [iters]  - allocate `iters` * 4 KB arrays (~400 MB total for 100,000 iters)
 *                     while retaining a 256-entry ring buffer (~1 MB live set) to
 *                     measure peak RSS under --gc=stw vs --gc=none.
 */
public class GcAllocBench {
    static final class Node {
        final int v;
        final Node next;
        Node(int v, Node next) {
            this.v = v;
            this.next = next;
        }
    }

    static volatile long sink;

    static long runShort(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            Node a = new Node(i, null);
            Node b = new Node(i + 1, a);
            sum += b.v + b.next.v;
        }
        return sum;
    }

    static long runMedium(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            int[] buf = new int[64];
            buf[0] = i;
            buf[63] = i ^ 0x5A5A;
            sum += buf[0] + buf[63];
        }
        return sum;
    }

    static long runStress(int iters) {
        int[][] ring = new int[256][];
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            int[] chunk = new int[1024]; // ~4 KB payload
            chunk[0] = i;
            chunk[1023] = i + 7;
            ring[i & 255] = chunk;
            int[] prev = ring[(i + 1) & 255];
            if (prev != null) {
                sum += prev[0] + prev[1023];
            }
        }
        return sum;
    }

    public static void main(String[] args) {
        String mode = args.length > 0 ? args[0] : "short";
        int iters;
        if (args.length > 1) {
            iters = Integer.parseInt(args[1]);
        } else if ("medium".equals(mode)) {
            iters = 500_000;
        } else if ("stress".equals(mode)) {
            iters = 100_000;
        } else {
            iters = 2_000_000;
        }

        long t0 = System.nanoTime();
        long res;
        if ("medium".equals(mode)) {
            res = runMedium(iters);
        } else if ("stress".equals(mode)) {
            res = runStress(iters);
        } else {
            res = runShort(iters);
        }
        long elapsedNs = System.nanoTime() - t0;
        sink = res;
        System.out.println("MODE=" + mode + " ITERS=" + iters + " CHECKSUM=" + res + " MS=" + (elapsedNs / 1_000_000L));
    }
}
