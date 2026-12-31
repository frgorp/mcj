package jni;

/** Measure warmed calls, not dynamic linking, allocation, class loading or I/O. */
public class Bench {
    public static void main(String[] args) {
        System.loadLibrary("probe");
        byte[] block = new byte[1 << 20];
        for (int i = 0; i < block.length; i++) block[i] = (byte)(i & 63);
        run(100_000, 32, 100_000, block, false);
        run(10_000_000, 10_000, 1_000_000, block, true);
        long start = System.nanoTime();
        Probe.registerAgain(1_000_000);
        long end = System.nanoTime();
        Probe.check(Probe.registered(8) == 10, "replaced binding");
        System.out.println("RegisterNatives_1M_ns=" + (end - start));
    }

    static void run(int adds, int sums, int regs, byte[] block, boolean report) {
        long a = 0, b = 0, c = 0;
        long start = System.nanoTime();
        for (int i = 0; i < adds; i++) a += Probe.add(i, 1);
        long afterAdd = System.nanoTime();
        for (int i = 0; i < sums; i++) b += Probe.sum(block);
        long afterSum = System.nanoTime();
        for (int i = 0; i < regs; i++) c += Probe.registered(i);
        long end = System.nanoTime();
        Probe.check(a == (long)adds * (adds + 1) / 2 && b == (long)sums * block.length * 63 / 2 &&
                    c == (long)regs * (regs + 1) / 2, "benchmark checksums");
        if (report) {
            System.out.println("add_10M_ns=" + (afterAdd - start));
            System.out.println("sum_10k_1MiB_ns=" + (afterSum - afterAdd));
            System.out.println("registered_1M_ns=" + (end - afterSum));
        }
    }
}
