import java.io.File;
import java.io.FileDescriptor;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.io.SyncFailedException;
import java.lang.reflect.Field;
import java.nio.Buffer;
import java.nio.ByteBuffer;
import java.nio.CharBuffer;
import java.nio.DoubleBuffer;
import java.nio.FloatBuffer;
import java.nio.IntBuffer;
import java.nio.LongBuffer;
import java.nio.ShortBuffer;
import java.security.KeyStore;

public final class Fr57LibcoreTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static final class Holder {
        static final long SL = 0x1122334455667788L;
        byte b = -5;
        char c = 0xFFFF;
        short s = -123;
        int i = Integer.MIN_VALUE;
        long l = -0x0102030405060708L;
        String str = "nope";
    }

    private static void testBufferAddress(boolean isAot) throws Exception {
        if (!isAot) return;
        Field f = Buffer.class.getDeclaredField("address");
        f.setAccessible(true);

        ByteBuffer db = ByteBuffer.allocateDirect(64);
        long base = f.getLong(db);
        check(base != 0L, "direct ByteBuffer address non-zero");
        check(f.getLong(db.duplicate()) == base, "duplicate address");
        check(f.getLong(db.asReadOnlyBuffer()) == base, "readonly address");
        check(((Long) f.get(db)).longValue() == base, "Field.get boxed address");

        db.position(8);
        ByteBuffer sl = db.slice();
        check(f.getLong(sl) == base + 8L, "slice address +8");

        db.position(12);
        IntBuffer ib = db.asIntBuffer();
        check(f.getLong(ib) == base + 12L, "asIntBuffer address +12");
        ib.position(1);
        check(f.getLong(ib.slice()) == base + 16L, "IntBuffer slice address +16");

        db.position(16);
        check(f.getLong(db.asLongBuffer()) == base + 16L, "asLongBuffer address +16");
        db.position(4);
        check(f.getLong(db.asShortBuffer()) == base + 4L, "asShortBuffer address +4");
        db.position(2);
        check(f.getLong(db.asCharBuffer()) == base + 2L, "asCharBuffer address +2");
        db.position(8);
        check(f.getLong(db.asFloatBuffer()) == base + 8L, "asFloatBuffer address +8");
        db.position(24);
        check(f.getLong(db.asDoubleBuffer()) == base + 24L, "asDoubleBuffer address +24");

        // Heap buffers and heap views must return 0.
        ByteBuffer hb = ByteBuffer.allocate(64);
        check(f.getLong(hb) == 0L, "heap ByteBuffer address 0");
        check(f.getLong(ByteBuffer.wrap(new byte[16])) == 0L, "wrapped ByteBuffer address 0");
        check(f.getLong(hb.asIntBuffer()) == 0L, "heap IntBuffer view address 0");
        check(f.getLong(IntBuffer.allocate(4)) == 0L, "heap IntBuffer address 0");
        check(f.getLong(LongBuffer.allocate(4)) == 0L, "heap LongBuffer address 0");
        check(f.getLong(ShortBuffer.allocate(4)) == 0L, "heap ShortBuffer address 0");
        check(f.getLong(CharBuffer.allocate(4)) == 0L, "heap CharBuffer address 0");
        check(f.getLong(FloatBuffer.allocate(4)) == 0L, "heap FloatBuffer address 0");
        check(f.getLong(DoubleBuffer.allocate(4)) == 0L, "heap DoubleBuffer address 0");
    }

    private static void testFileDescriptor() throws Exception {
        check(Class.forName("java.io.FileDescriptor") == FileDescriptor.class, "forName FileDescriptor");
        check(FileDescriptor.in != null && FileDescriptor.in == FileDescriptor.in, "FD.in singleton");
        check(FileDescriptor.out != null && FileDescriptor.out == FileDescriptor.out, "FD.out singleton");
        check(FileDescriptor.err != null && FileDescriptor.err == FileDescriptor.err, "FD.err singleton");
        check(FileDescriptor.in != FileDescriptor.out && FileDescriptor.out != FileDescriptor.err, "FD distinct");
        check(FileDescriptor.in.valid() && FileDescriptor.out.valid() && FileDescriptor.err.valid(), "std FDs valid");

        FileDescriptor empty = new FileDescriptor();
        check(!empty.valid(), "new FD invalid");
        boolean threw = false;
        try { empty.sync(); } catch (SyncFailedException e) { threw = true; }
        check(threw, "empty FD sync throws SyncFailedException");

        File tmp = File.createTempFile("mcj_fr57_fd_", ".bin");
        try {
            FileOutputStream fos = new FileOutputStream(tmp);
            FileDescriptor ofd = fos.getFD();
            check(ofd != null && ofd.valid(), "FOS FD valid");
            check(fos.getFD() == ofd, "FOS getFD stable");
            fos.write(new byte[] { 1, 2, 3, 4 });
            fos.flush();
            ofd.sync();
            System.gc();
            check(ofd.valid() && fos.getFD() == ofd, "FOS FD survives GC");
            fos.close();
            check(!ofd.valid(), "FOS FD invalid after close");
            threw = false;
            try { ofd.sync(); } catch (IOException e) { threw = true; }
            check(threw, "closed FOS FD sync throws IOException");

            FileInputStream fis = new FileInputStream(tmp);
            FileDescriptor ifd = fis.getFD();
            check(ifd != null && ifd.valid() && fis.getFD() == ifd, "FIS FD valid & stable");
            fis.close();
            check(!ifd.valid(), "FIS FD invalid after close");

            RandomAccessFile raf = new RandomAccessFile(tmp, "rw");
            FileDescriptor rfd = raf.getFD();
            check(rfd != null && rfd.valid() && raf.getFD() == rfd, "RAF FD valid & stable");
            rfd.sync();
            raf.close();
            check(!rfd.valid(), "RAF FD invalid after close");
        } finally {
            tmp.delete();
        }
    }

    private static void testFieldGetLong() throws Exception {
        Holder h = new Holder();
        Field fsl = Holder.class.getDeclaredField("SL");
        Field fb = Holder.class.getDeclaredField("b");
        Field fc = Holder.class.getDeclaredField("c");
        Field fs = Holder.class.getDeclaredField("s");
        Field fi = Holder.class.getDeclaredField("i");
        Field fl = Holder.class.getDeclaredField("l");
        Field fstr = Holder.class.getDeclaredField("str");
        fsl.setAccessible(true); fb.setAccessible(true); fc.setAccessible(true);
        fs.setAccessible(true); fi.setAccessible(true); fl.setAccessible(true);
        fstr.setAccessible(true);

        check(fsl.getLong(null) == 0x1122334455667788L, "static final long");
        check(fb.getLong(h) == -5L, "byte sign-extend");
        check(fc.getLong(h) == 65535L, "char zero-extend");
        check(fs.getLong(h) == -123L, "short sign-extend");
        check(fi.getLong(h) == (long) Integer.MIN_VALUE, "int widen");
        check(fl.getLong(h) == -0x0102030405060708L, "instance long");

        boolean threw = false;
        try { fstr.getLong(h); } catch (IllegalArgumentException e) { threw = true; }
        check(threw, "String getLong throws IAE");

        threw = false;
        try { fl.getLong(null); } catch (NullPointerException e) { threw = true; }
        check(threw, "instance getLong(null) throws NPE");
    }

    private static void testThreadApis() throws Exception {
        Thread.State[] states = Thread.State.values();
        check(states.length == 6, "6 Thread.States");
        check(states[0] == Thread.State.NEW && "NEW".equals(states[0].name()), "NEW");
        check(states[1] == Thread.State.RUNNABLE, "RUNNABLE");
        check(states[2] == Thread.State.BLOCKED, "BLOCKED");
        check(states[3] == Thread.State.WAITING, "WAITING");
        check(states[4] == Thread.State.TIMED_WAITING, "TIMED_WAITING");
        check(states[5] == Thread.State.TERMINATED, "TERMINATED");
        check(Thread.State.valueOf("RUNNABLE") == Thread.State.RUNNABLE, "valueOf RUNNABLE");
        boolean threw = false;
        try { Thread.State.valueOf("BOGUS"); } catch (IllegalArgumentException e) { threw = true; }
        check(threw, "valueOf BOGUS throws IAE");

        check(Thread.currentThread().getState() == Thread.State.RUNNABLE, "currentThread RUNNABLE");

        final Object gate = new Object();
        final boolean[] entered = new boolean[] { false };
        final boolean[] release = new boolean[] { false };
        Thread t = new Thread(new Runnable() {
            @Override
            public void run() {
                synchronized (gate) {
                    entered[0] = true;
                    gate.notifyAll();
                    while (!release[0]) {
                        try { gate.wait(); } catch (InterruptedException e) { break; }
                    }
                }
            }
        });
        check(t.getState() == Thread.State.NEW, "fresh thread NEW");
        t.start();
        synchronized (gate) {
            while (!entered[0]) gate.wait();
        }
        Thread.sleep(20);
        synchronized (gate) {
            Thread.State st = t.getState();
            check(st == Thread.State.WAITING || st == Thread.State.RUNNABLE, "waiting thread state: " + st);
            release[0] = true;
            gate.notifyAll();
        }
        t.join();
        check(t.getState() == Thread.State.TERMINATED, "joined thread TERMINATED");

        Thread.UncaughtExceptionHandler prev = Thread.getDefaultUncaughtExceptionHandler();
        try {
            check(prev == null, "default UEH initially null");
            Thread.UncaughtExceptionHandler custom = new Thread.UncaughtExceptionHandler() {
                @Override
                public void uncaughtException(Thread th, Throwable e) {}
            };
            Thread.setDefaultUncaughtExceptionHandler(custom);
            System.gc();
            check(Thread.getDefaultUncaughtExceptionHandler() == custom, "default UEH round-trip + GC");
            Thread.setDefaultUncaughtExceptionHandler(null);
            check(Thread.getDefaultUncaughtExceptionHandler() == null, "default UEH cleared");
        } finally {
            Thread.setDefaultUncaughtExceptionHandler(prev);
        }
    }

    private static void testFilePermissions() throws Exception {
        File missing = new File(System.getProperty("java.io.tmpdir"), "mcj_fr57_no_such_file_987654");
        missing.delete();
        check(!missing.setReadable(true), "missing setReadable");
        check(!missing.setReadable(true, false), "missing setReadable2");
        check(!missing.setWritable(true), "missing setWritable");
        check(!missing.setWritable(true, false), "missing setWritable2");
        check(!missing.setExecutable(true), "missing setExecutable");
        check(!missing.setExecutable(true, false), "missing setExecutable2");

        File tmp = File.createTempFile("mcj_fr57_perm_", ".tmp");
        try {
            check(tmp.setWritable(false), "setWritable(false)");
            check(tmp.setWritable(true), "setWritable(true)");
            check(tmp.canWrite(), "canWrite after restore");
            check(tmp.setWritable(true, false), "setWritable(true, false)");
            check(tmp.setExecutable(true), "setExecutable(true)");
            check(tmp.canExecute(), "canExecute after setExecutable(true)");
            check(tmp.setExecutable(false), "setExecutable(false)");
            check(tmp.setExecutable(true, false), "setExecutable(true, false)");
            check(tmp.setExecutable(false, false), "setExecutable(false, false)");
            check(tmp.setReadable(true), "setReadable(true)");
            check(tmp.setReadable(true, false), "setReadable(true, false)");
        } finally {
            tmp.setWritable(true);
            tmp.delete();
        }
    }

    private static void testKeyStoreLoadParam() throws Exception {
        KeyStore ks = KeyStore.getInstance(KeyStore.getDefaultType());
        ks.load((KeyStore.LoadStoreParameter) null);
        check(ks.size() == 0, "KeyStore.load(null) empty");
    }

    public static void main(String[] args) throws Exception {
        boolean isAot = "mcj-aot".equals(System.getProperty("java.vm.name"));
        testBufferAddress(isAot);
        testFileDescriptor();
        testFieldGetLong();
        testThreadApis();
        testFilePermissions();
        testKeyStoreLoadParam();
        System.out.println("FR57_LIBCORE_OK");
    }
}
