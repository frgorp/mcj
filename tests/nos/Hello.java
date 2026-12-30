import java.nio.file.Files;
import java.nio.file.Path;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicInteger;
import java.io.BufferedReader;
import java.io.InputStreamReader;

public final class Hello {
    private static long hotLoop() {
        long result = 0;
        for (int i = 0; i < 5_000_000; ++i) result += i;
        return result;
    }
    public static void main(String[] args) throws Exception {
        var release = new CountDownLatch(1);
        var ready = new CountDownLatch(3);
        var ran = new AtomicInteger();
        Thread[] threads = new Thread[3];
        for (int i = 0; i < threads.length; ++i) {
            threads[i] = new Thread(() -> {
                ready.countDown();
                try { release.await(); } catch (InterruptedException e) { throw new AssertionError(e); }
                ran.incrementAndGet();
            });
            threads[i].start();
        }
        ready.await();
        long old = Long.parseLong(Files.readSymbolicLink(Path.of("/proc/self")).toString());
        long before = hotLoop(); // exercise JIT mappings before and after checkpoint
        System.gc();
        var reader = new BufferedReader(new InputStreamReader(System.in));
        long start = System.nanoTime();
        Files.createFile(Path.of(args[0]));
        String input = reader.readLine();
        if (input == null || System.nanoTime() <= start || hotLoop() != before) throw new AssertionError();
        release.countDown();
        for (Thread t : threads) t.join();
        byte[] data = new byte[50 << 20];
        for (int i = 0; i < data.length; i += 4096) data[i] = 1;
        System.gc();
        long pid = ProcessHandle.current().pid();
        System.out.printf("Hello pid=%d old=%d input=%s threads=%d bytes=%d%n",
                          pid, old, input, ran.get(), data.length);
        if (pid == old || !Long.toString(pid).equals(Files.readSymbolicLink(Path.of("/proc/self")).toString())
                || ran.get() != 3 || data[data.length - 4096] != 1) throw new AssertionError();
    }
}
