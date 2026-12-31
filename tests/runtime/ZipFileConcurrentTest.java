import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.util.Enumeration;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.zip.CRC32;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import java.util.zip.ZipOutputStream;

// Regression test for FR-39: mmap-backed ZipFile with thread-local z_stream reuse,
// lock-free concurrent getInputStream vs close(), corrupt/truncated entry handling,
// and repeated open/close under tight STW GC.
public final class ZipFileConcurrentTest {
    private static final int NUM_ENTRIES = 1200;
    private static final int NUM_THREADS = 16;

    private static void check(boolean cond, String msg) {
        if (!cond) {
            throw new AssertionError("FAIL: " + msg);
        }
    }

    private static byte[] expectedPayload(int idx) {
        int kind = idx % 10;
        if (kind == 0) {
            return new byte[0];
        }
        int len = (kind == 9) ? (4096 + (idx * 37) % 8192) : (16 + (idx * 29) % 512);
        byte[] out = new byte[len];
        for (int i = 0; i < len; i++) {
            out[i] = (byte) ((idx * 31 + i * 17 + (i >>> 5)) & 0xff);
        }
        return out;
    }

    private static String entryName(int idx) {
        if (idx % 10 == 0) {
            return "empty/e" + idx + ".bin";
        }
        return ((idx & 1) == 0 ? "stored/s" : "deflated/d") + idx + ".dex";
    }

    private static byte[] readAll(InputStream in) throws IOException {
        ByteArrayOutputStream baos = new ByteArrayOutputStream();
        byte[] buf = new byte[1024];
        int n;
        while ((n = in.read(buf, 0, buf.length)) >= 0) {
            if (n > 0) {
                baos.write(buf, 0, n);
            }
        }
        return baos.toByteArray();
    }

    private static boolean bytesEqual(byte[] a, byte[] b) {
        if (a.length != b.length) return false;
        for (int i = 0; i < a.length; i++) {
            if (a[i] != b[i]) return false;
        }
        return true;
    }

    private static void buildZip(File f, int count) throws IOException {
        FileOutputStream fos = new FileOutputStream(f);
        try {
            ZipOutputStream zos = new ZipOutputStream(fos);
            try {
                for (int i = 0; i < count; i++) {
                    byte[] data = expectedPayload(i);
                    ZipEntry ze = new ZipEntry(entryName(i));
                    boolean stored = (i & 1) == 0;
                    if (stored) {
                        ze.setMethod(ZipEntry.STORED);
                        ze.setSize(data.length);
                        CRC32 crc = new CRC32();
                        crc.update(data, 0, data.length);
                        ze.setCrc(crc.getValue());
                    } else {
                        ze.setMethod(ZipEntry.DEFLATED);
                    }
                    zos.putNextEntry(ze);
                    if (data.length > 0) {
                        zos.write(data, 0, data.length);
                    }
                    zos.closeEntry();
                }
            } finally {
                zos.close();
            }
        } finally {
            fos.close();
        }
    }

    private static void testBasicAndConcurrentReads(File zipPath) throws Exception {
        ZipFile zf = new ZipFile(zipPath);
        try {
            check(zf.size() == NUM_ENTRIES, "size mismatch: " + zf.size());
            check(zf.getName().equals(zipPath.getPath()), "getName mismatch");
            check(zf.getEntry("does/not/exist") == null, "missing entry should be null");

            int enumCount = 0;
            Enumeration<? extends ZipEntry> en = zf.entries();
            while (en.hasMoreElements()) {
                ZipEntry e = en.nextElement();
                check(e != null && e.getName() != null, "null enumerated entry");
                enumCount++;
            }
            check(enumCount == NUM_ENTRIES, "enumeration count mismatch: " + enumCount);

            // Unknown ZipEntry passed to getInputStream returns null.
            check(zf.getInputStream(new ZipEntry("nope.bin")) == null, "unknown entry stream");

            final ZipFile shared = zf;
            final CountDownLatch go = new CountDownLatch(1);
            final AtomicReference<Throwable> firstErr = new AtomicReference<>();
            final AtomicInteger okReads = new AtomicInteger();
            Thread[] threads = new Thread[NUM_THREADS];
            for (int t = 0; t < NUM_THREADS; t++) {
                final int tid = t;
                threads[t] = new Thread(() -> {
                    try {
                        go.await();
                        // Each thread reads all entries in a distinct permutation (2 passes).
                        for (int pass = 0; pass < 2; pass++) {
                            int start = (tid * 73 + pass * 199) % NUM_ENTRIES;
                            for (int k = 0; k < NUM_ENTRIES; k++) {
                                int idx = (start + k * 7) % NUM_ENTRIES;
                                String name = entryName(idx);
                                ZipEntry e = shared.getEntry(name);
                                if (e == null) {
                                    throw new AssertionError("missing entry " + name);
                                }
                                InputStream in = shared.getInputStream(e);
                                if (in == null) {
                                    throw new AssertionError("null stream " + name);
                                }
                                byte[] got;
                                try {
                                    got = readAll(in);
                                } finally {
                                    in.close();
                                }
                                byte[] exp = expectedPayload(idx);
                                if (!bytesEqual(got, exp)) {
                                    throw new AssertionError("content mismatch idx=" + idx
                                        + " got=" + got.length + " exp=" + exp.length);
                                }
                                okReads.incrementAndGet();
                            }
                        }
                    } catch (Throwable ex) {
                        firstErr.compareAndSet(null, ex);
                    }
                });
                threads[t].start();
            }
            go.countDown();
            for (int t = 0; t < NUM_THREADS; t++) {
                threads[t].join();
            }
            if (firstErr.get() != null) {
                throw new AssertionError("concurrent read failed", firstErr.get());
            }
            check(okReads.get() == NUM_THREADS * NUM_ENTRIES * 2,
                "unexpected okReads: " + okReads.get());
        } finally {
            zf.close();
        }
        // Idempotent close + post-close contract.
        zf.close();
        check(zf.getName().equals(zipPath.getPath()), "getName after close");
        boolean threw = false;
        try {
            zf.size();
        } catch (IllegalStateException e) {
            threw = true;
        }
        check(threw, "size() after close must throw ISE");
        threw = false;
        try {
            zf.getEntry(entryName(1));
        } catch (IllegalStateException e) {
            threw = true;
        }
        check(threw, "getEntry() after close must throw ISE");
        threw = false;
        try {
            zf.getInputStream(new ZipEntry(entryName(1)));
        } catch (IllegalStateException e) {
            threw = true;
        }
        check(threw, "getInputStream() after close must throw ISE");
    }

    private static void testConcurrentCloseRace(File zipPath) throws Exception {
        for (int round = 0; round < 20; round++) {
            final ZipFile zf = new ZipFile(zipPath);
            final ZipEntry[] entries = new ZipEntry[NUM_THREADS];
            for (int i = 0; i < NUM_THREADS; i++) {
                entries[i] = zf.getEntry(entryName((i * 13 + 1) % NUM_ENTRIES));
            }
            final CountDownLatch go = new CountDownLatch(1);
            final AtomicReference<Throwable> bad = new AtomicReference<>();
            Thread[] readers = new Thread[NUM_THREADS];
            for (int t = 0; t < NUM_THREADS; t++) {
                final int tid = t;
                final int idx = (tid * 13 + 1) % NUM_ENTRIES;
                final byte[] exp = expectedPayload(idx);
                readers[t] = new Thread(() -> {
                    try {
                        go.await();
                        for (int k = 0; k < 200; k++) {
                            try {
                                InputStream in = zf.getInputStream(entries[tid]);
                                if (in == null) continue;
                                byte[] got = readAll(in);
                                in.close();
                                if (!bytesEqual(got, exp)) {
                                    throw new AssertionError("corrupt payload under close race");
                                }
                            } catch (IllegalStateException | IOException expected) {
                                // Expected once close() completes.
                                break;
                            }
                        }
                    } catch (Throwable ex) {
                        bad.compareAndSet(null, ex);
                    }
                });
                readers[t].start();
            }
            Thread closer1 = new Thread(() -> {
                try {
                    go.await();
                    Thread.yield();
                    zf.close();
                } catch (Throwable ex) {
                    bad.compareAndSet(null, ex);
                }
            });
            Thread closer2 = new Thread(() -> {
                try {
                    go.await();
                    zf.close();
                } catch (Throwable ex) {
                    bad.compareAndSet(null, ex);
                }
            });
            closer1.start();
            closer2.start();
            go.countDown();
            for (int t = 0; t < NUM_THREADS; t++) readers[t].join();
            closer1.join();
            closer2.join();
            if (bad.get() != null) {
                throw new AssertionError("close race failed round=" + round, bad.get());
            }
        }
    }

    private static void testMalformedAndTruncated(File dir) throws Exception {
        // 1. Too small (< 22 bytes)
        File tiny = new File(dir, "tiny.zip");
        FileOutputStream fos = new FileOutputStream(tiny);
        fos.write(new byte[] { 1, 2, 3, 4 });
        fos.close();
        boolean threw = false;
        try {
            new ZipFile(tiny).close();
        } catch (IOException e) {
            threw = true;
        }
        check(threw, "tiny zip must fail");

        // 2. Garbage without EOCD
        File junk = new File(dir, "junk.zip");
        fos = new FileOutputStream(junk);
        fos.write(new byte[128]);
        fos.close();
        threw = false;
        try {
            new ZipFile(junk).close();
        } catch (IOException e) {
            threw = true;
        }
        check(threw, "junk zip must fail");

        // 3. Corrupt DEFLATED payload, followed by valid DEFLATED entry on the same thread
        // (verifies TLS z_stream recovers cleanly after an inflate error).
        File corrupt = new File(dir, "corrupt.zip");
        fos = new FileOutputStream(corrupt);
        ZipOutputStream zos = new ZipOutputStream(fos);
        byte[] badPayload = new byte[512];
        byte[] goodPayload = new byte[512];
        for (int i = 0; i < 512; i++) {
            badPayload[i] = (byte) (i ^ 0x5a);
            goodPayload[i] = (byte) (i ^ 0xa5);
        }
        zos.putNextEntry(new ZipEntry("bad.bin"));
        zos.write(badPayload);
        zos.closeEntry();
        zos.putNextEntry(new ZipEntry("good.bin"));
        zos.write(goodPayload);
        zos.closeEntry();
        zos.close();
        fos.close();

        // Flip compressed bytes of "bad.bin" right after its local header (30 + 7 = 37).
        RandomAccessFile raf = new RandomAccessFile(corrupt, "rw");
        for (int i = 37; i < 53; i++) {
            raf.seek(i);
            int b = raf.read();
            raf.seek(i);
            raf.write(b ^ 0xff);
        }
        raf.close();

        ZipFile zf = new ZipFile(corrupt);
        try {
            boolean badThrew = false;
            try {
                InputStream in = zf.getInputStream(zf.getEntry("bad.bin"));
                readAll(in);
                in.close();
            } catch (IOException e) {
                badThrew = true;
            }
            check(badThrew, "corrupt deflated entry must fail");

            InputStream goodIn = zf.getInputStream(zf.getEntry("good.bin"));
            byte[] got = readAll(goodIn);
            goodIn.close();
            check(bytesEqual(got, goodPayload), "TLS z_stream must recover after corrupt entry");
        } finally {
            zf.close();
        }
    }

    private static void testRepeatedOpenCloseUnderGc(File zipPath) throws Exception {
        for (int i = 0; i < 150; i++) {
            ZipFile zf = new ZipFile(zipPath);
            ZipEntry e = zf.getEntry(entryName((i * 17 + 1) % NUM_ENTRIES));
            InputStream in = zf.getInputStream(e);
            byte[] got = readAll(in);
            in.close();
            check(bytesEqual(got, expectedPayload((i * 17 + 1) % NUM_ENTRIES)),
                "repeat read mismatch i=" + i);
            zf.close();
            // Allocate garbage to encourage STW GC cycles under --mcj-gc-arena=16M.
            byte[] junk = new byte[128 * 1024];
            if (junk.length != 128 * 1024) throw new AssertionError();
        }
        // Unclosed instances dropped for GC finalizer cleanup.
        for (int i = 0; i < 40; i++) {
            ZipFile leaked = new ZipFile(zipPath);
            check(leaked.size() == NUM_ENTRIES, "unclosed size");
        }
        System.gc();
    }

    public static void main(String[] args) throws Exception {
        File dir = new File(System.getProperty("java.io.tmpdir", "/tmp"),
            "mcj-zip-test-" + System.nanoTime());
        check(dir.mkdirs(), "mkdirs failed: " + dir);
        File zipPath = new File(dir, "many.zip");
        try {
            buildZip(zipPath, NUM_ENTRIES);
            testBasicAndConcurrentReads(zipPath);
            testConcurrentCloseRace(zipPath);
            testMalformedAndTruncated(dir);
            testRepeatedOpenCloseUnderGc(zipPath);
            System.out.println("ZIPFILE_CONCURRENT_OK");
        } finally {
            File[] files = dir.listFiles();
            if (files != null) {
                for (File f : files) f.delete();
            }
            dir.delete();
        }
    }
}
