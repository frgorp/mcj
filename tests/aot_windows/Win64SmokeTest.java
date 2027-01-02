package test;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.zip.Deflater;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import java.util.zip.ZipOutputStream;

public class Win64SmokeTest {
    private static native byte jniByte(byte b, boolean z);
    private static native short jniShort(short s, char c);
    private static native char jniChar(char c, short s);
    private static native boolean jniBool(boolean z, byte b);
    private native byte instNarrow(byte b, short s, char c, boolean z);

    private static volatile int workerSum;

    public static void main(String[] args) throws Exception {
        // File separator helpers (String + char parity)
        String sep = File.separator + File.pathSeparator
                + File.separatorChar + File.pathSeparatorChar;
        if (sep.length() != 4) throw new IllegalStateException("sep");

        // Exceptions and SEH unwinding
        int caught = 0;
        try {
            if (args.length >= 0) throw new IOException("expected");
        } catch (IOException e) {
            caught = "expected".equals(e.getMessage()) ? 1 : -1;
        } finally {
            caught += 10;
        }
        if (caught != 11) throw new IllegalStateException("catch");

        // Deflater (static zlib linkage)
        byte[] input = "win64-zlib-smoke-win64-zlib-smoke-win64-zlib-smoke".getBytes("UTF-8");
        Deflater def = new Deflater();
        def.setInput(input);
        def.finish();
        byte[] comp = new byte[256];
        int n = def.deflate(comp);
        def.end();
        if (n <= 0) throw new IllegalStateException("deflate");

        // File I/O + ZipOutputStream + ZipFile
        File tmp = File.createTempFile("win64-smoke-", ".zip");
        try {
            ZipOutputStream zos = new ZipOutputStream(new FileOutputStream(tmp));
            zos.putNextEntry(new ZipEntry("a.txt"));
            zos.write(input);
            zos.closeEntry();
            zos.close();

            FileInputStream fis = new FileInputStream(tmp);
            int first = fis.read();
            fis.close();
            if (first != 'P') throw new IllegalStateException("zip magic");

            ZipFile zf = new ZipFile(tmp);
            ZipEntry ze = zf.getEntry("a.txt");
            InputStream is = zf.getInputStream(ze);
            ByteArrayOutputStream baos = new ByteArrayOutputStream();
            byte[] buf = new byte[64];
            int r;
            while ((r = is.read(buf)) >= 0) {
                baos.write(buf, 0, r);
            }
            is.close();
            zf.close();
            if (baos.toByteArray().length != input.length) {
                throw new IllegalStateException("zip read");
            }
        } finally {
            tmp.delete();
        }

        // Multi-threaded allocation and GC
        Thread t = new Thread(new Runnable() {
            @Override
            public void run() {
                int acc = 0;
                for (int i = 0; i < 200; i++) {
                    byte[] b = new byte[256];
                    b[0] = (byte) i;
                    acc += b[0] & 0xff;
                }
                workerSum = acc;
            }
        });
        t.start();
        t.join();
        System.gc();

        // Keep JNI loader and narrow-type wrappers reachable for Win64 ABI/IR checks
        if (args.length == 999) {
            System.loadLibrary("win64_smoke_dummy");
            byte b = jniByte((byte) -1, true);
            short s = jniShort((short) -2, (char) 0xff00);
            char c = jniChar((char) 65, (short) 7);
            boolean z = jniBool(false, b);
            byte r = new Win64SmokeTest().instNarrow(b, s, c, z);
            System.out.println("JNI:" + r + ":" + s + ":" + (int) c + ":" + z);
        }

        System.out.println("WIN64_SMOKE_OK:" + n + ":" + workerSum);
    }
}
