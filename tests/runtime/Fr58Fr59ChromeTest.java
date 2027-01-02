import java.io.File;
import java.io.FileDescriptor;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.lang.reflect.AccessibleObject;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.MappedByteBuffer;
import java.nio.ReadOnlyBufferException;
import java.nio.channels.Channel;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import sun.misc.Unsafe;

public class Fr58Fr59ChromeTest {
    private static class Sample {
        private int secret;
        private Sample(int v) { this.secret = v; }
        private int twice() { return this.secret * 2; }
    }

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static void churnGc() {
        for (int i = 0; i < 64; i++) {
            byte[] b = new byte[4096];
            if (b[0] != 0) throw new AssertionError("non-zero");
        }
        System.gc();
    }

    private static void testAccessibleObject() throws Exception {
        // Keep Sample.twice() reachable for AOT Method.invoke trampoline emission.
        check(new Sample(0).twice() == 0, "keep Sample.twice");
        Class<?> cls = Sample.class;
        Field f = cls.getDeclaredField("secret");
        Method m = cls.getDeclaredMethod("twice");
        Constructor<?> c = cls.getDeclaredConstructor(int.class);

        // Compile-time & runtime hierarchy
        check(f instanceof AccessibleObject, "Field instanceof AccessibleObject");
        check(m instanceof AccessibleObject, "Method instanceof AccessibleObject");
        check(c instanceof AccessibleObject, "Constructor instanceof AccessibleObject");
        check(AccessibleObject.class.isAssignableFrom(Field.class), "isAssignableFrom Field");
        check(AccessibleObject.class.isAssignableFrom(Method.class), "isAssignableFrom Method");
        check(AccessibleObject.class.isAssignableFrom(Constructor.class), "isAssignableFrom Constructor");
        check(AccessibleObject.class.isInstance(f), "isInstance Field");
        check(!AccessibleObject.class.isInstance("not-accessible"), "!isInstance String");
        check(Field.class.getSuperclass() == AccessibleObject.class, "Field superclass");
        boolean cce = false;
        try {
            Object s = "not-accessible";
            AccessibleObject bad = (AccessibleObject) s;
            if (bad != null) throw new AssertionError("unreachable");
        } catch (ClassCastException expected) {
            cce = true;
        }
        check(cce, "checkcast String to AccessibleObject throws CCE");

        // Dynamic checkcast + virtual setAccessible/isAccessible/trySetAccessible on AccessibleObject
        AccessibleObject af = (AccessibleObject) (Object) f;
        AccessibleObject am = (AccessibleObject) (Object) m;
        AccessibleObject ac = (AccessibleObject) (Object) c;
        check(!af.isAccessible() && !am.isAccessible() && !ac.isAccessible(), "initially inaccessible");

        af.setAccessible(true);
        check(af.isAccessible() && f.isAccessible(), "Field shared accessible flag true");
        f.setAccessible(false);
        check(!af.isAccessible() && !f.isAccessible(), "Field shared accessible flag false");

        am.setAccessible(true);
        check(am.isAccessible() && m.isAccessible(), "Method shared accessible flag true");
        m.setAccessible(false);
        check(!am.isAccessible() && !m.isAccessible(), "Method shared accessible flag false");

        ac.setAccessible(true);
        check(ac.isAccessible() && c.isAccessible(), "Constructor shared accessible flag true");
        c.setAccessible(false);
        check(!ac.isAccessible() && !c.isAccessible(), "Constructor shared accessible flag false");

        check(af.trySetAccessible() && af.isAccessible(), "Field trySetAccessible");
        check(m.trySetAccessible() && am.isAccessible(), "Method trySetAccessible");
        check(c.trySetAccessible() && ac.isAccessible(), "Constructor trySetAccessible");

        // Static AccessibleObject.setAccessible(AccessibleObject[], boolean)
        AccessibleObject.setAccessible(new AccessibleObject[0], true);
        AccessibleObject[] arr = new AccessibleObject[] { f, m, c };
        AccessibleObject.setAccessible(arr, false);
        check(!af.isAccessible() && !am.isAccessible() && !ac.isAccessible(), "array setAccessible false");
        AccessibleObject.setAccessible(arr, true);
        check(af.isAccessible() && am.isAccessible() && ac.isAccessible(), "array setAccessible true");

        // Exercise reflected private constructor, field, and method after AccessibleObject.setAccessible
        Object inst = c.newInstance(21);
        check(f.getInt(inst) == 21, "private field getInt");
        check(Integer.valueOf(42).equals(m.invoke(inst)), "private method invoke");
        f.setInt(inst, 50);
        check(Integer.valueOf(100).equals(m.invoke(inst)), "private field setInt + invoke");

        // Null array / null element checks
        boolean threw = false;
        try { AccessibleObject.setAccessible((AccessibleObject[]) null, true); }
        catch (NullPointerException expected) { threw = true; }
        check(threw, "setAccessible(null, true) NPE");
        threw = false;
        try { AccessibleObject.setAccessible(new AccessibleObject[] { f, null }, true); }
        catch (NullPointerException expected) { threw = true; }
        check(threw, "setAccessible([f, null], true) NPE");

        // Protobuf-lite UnsafeUtil-style lookup via Field + ((AccessibleObject) uf).setAccessible(true)
        Class<?> unsafeCls = Unsafe.class;
        Unsafe unsafe = null;
        Field[] ufields = unsafeCls.getDeclaredFields();
        for (int i = 0; i < ufields.length; i++) {
            Field uf = ufields[i];
            if ("theUnsafe".equals(uf.getName())) {
                AccessibleObject uao = (AccessibleObject) uf;
                uao.setAccessible(true);
                Object cand = uf.get(null);
                if (unsafeCls.isInstance(cand)) {
                    unsafe = (Unsafe) cand;
                    break;
                }
            }
        }
        check(unsafe != null, "sun.misc.Unsafe.theUnsafe resolved");
        long off = unsafe.objectFieldOffset(f);
        int val = unsafe.getInt(inst, off);
        check(val == 50, "Unsafe.getInt via objectFieldOffset: " + val);
    }

    private static void testFileInputStreamChannel() throws Exception {
        File tmp = File.createTempFile("mcj-fis-ch-", ".bin");
        tmp.deleteOnExit();
        try {
            byte[] payload = "0123456789abcdefghijklmnopqrstuvwxyz".getBytes(StandardCharsets.UTF_8);
            FileOutputStream fos = new FileOutputStream(tmp);
            try {
                fos.write(payload);
            } finally {
                fos.close();
            }

            FileInputStream fis = new FileInputStream(tmp);
            FileDescriptor fd = fis.getFD();
            check(fd != null && fd.valid(), "fis.getFD() valid");
            check(fis.available() == payload.length, "fis.available() initial");
            check(fis.read() == '0', "fis.read() first byte");

            FileChannel ch = fis.getChannel();
            check(ch != null && ((Channel) ch).isOpen(), "ch non-null and open");
            check(fis.getChannel() == ch, "getChannel returns cached instance");
            check(ch.size() == payload.length, "ch.size()");
            check(ch.position() == 1L, "ch.position() after fis.read()");

            ByteBuffer bb = ByteBuffer.allocate(5);
            int n = ch.read(bb);
            check(n == 5, "ch.read count");
            check("12345".equals(new String(bb.array(), 0, n, StandardCharsets.UTF_8)), "ch.read bytes");
            check(ch.position() == 6L, "ch.position() after ch.read");

            byte[] buf = new byte[4];
            check(fis.read(buf) == 4 && "6789".equals(new String(buf, StandardCharsets.UTF_8)), "fis.read(buf) after ch.read");
            check(ch.position() == 10L, "ch.position() after fis.read(buf)");

            check(fis.skip(5L) == 5L && ch.position() == 15L, "fis.skip updates ch.position");
            ch.position(2L);
            check(fis.read() == '2' && ch.position() == 3L, "ch.position(2) updates fis.read");
            check(fis.read(new byte[4], 0, 0) == 0, "fis.read 0 bytes when open");
            ByteBuffer pbb = ByteBuffer.allocate(4);
            check(ch.read(pbb, 20L) == 4 && "klmn".equals(new String(pbb.array(), StandardCharsets.UTF_8)),
                  "positional ch.read(bb, 20)");
            check(ch.position() == 3L, "positional read preserves ch.position");

            // GC retention of cached channel and fd_obj via fis
            churnGc();
            check(fis.getChannel() == ch && ((Channel) ch).isOpen(), "GC retention of ch");

            // MappedByteBuffer READ_ONLY
            MappedByteBuffer mbb = ch.map(FileChannel.MapMode.READ_ONLY, 10L, 6L);
            byte[] mapped = new byte[6];
            mbb.get(mapped);
            check("abcdef".equals(new String(mapped, StandardCharsets.UTF_8)), "map READ_ONLY bytes");
            boolean roThrew = false;
            try { mbb.put(0, (byte) 'Z'); } catch (ReadOnlyBufferException expected) { roThrew = true; }
            check(roThrew, "READ_ONLY MappedByteBuffer rejects put");

            // Read-only channel rejects write & map(READ_WRITE/PRIVATE) (JVM throws NonWritableChannelException; mcj throws IOException)
            boolean writeThrew = false;
            try { ch.write(ByteBuffer.wrap(new byte[] { 'x' })); }
            catch (IOException | IllegalStateException expected) { writeThrew = true; }
            check(writeThrew, "read-only channel rejects write");
            boolean emptyWriteThrew = false;
            try { ch.write(ByteBuffer.wrap(new byte[0])); }
            catch (IOException | IllegalStateException expected) { emptyWriteThrew = true; }
            check(emptyWriteThrew, "read-only channel rejects empty write");
            boolean rwMapThrew = false;
            try { ch.map(FileChannel.MapMode.READ_WRITE, 0L, 4L); }
            catch (IOException | IllegalStateException expected) { rwMapThrew = true; }
            check(rwMapThrew, "read-only channel rejects map(READ_WRITE)");
            boolean privMapThrew = false;
            try { ch.map(FileChannel.MapMode.PRIVATE, 0L, 4L); }
            catch (IOException | IllegalStateException expected) { privMapThrew = true; }
            check(privMapThrew, "read-only channel rejects map(PRIVATE)");

            // Closing fis closes ch
            fis.close();
            check(!((Channel) ch).isOpen(), "fis.close closes ch");
            check(!((Channel) fis.getChannel()).isOpen(), "getChannel after close is closed");
            check(!fis.getFD().valid(), "getFD invalid after close");
            boolean readClosed = false;
            try { fis.read(); } catch (IOException expected) { readClosed = true; }
            check(readClosed, "fis.read after close throws IOE");
            boolean chClosed = false;
            try { ch.read(ByteBuffer.allocate(2)); } catch (IOException expected) { chClosed = true; }
            check(chClosed, "ch.read after close throws IOE");

            // Closing ch closes fis
            FileInputStream fis2 = new FileInputStream(tmp.getAbsolutePath());
            FileChannel ch2 = fis2.getChannel();
            ((Channel) ch2).close();
            check(!fis2.getFD().valid(), "fis2.getFD invalid after ch2.close");
            boolean fis2Closed = false;
            try { fis2.read(); } catch (IOException expected) { fis2Closed = true; }
            check(fis2Closed, "fis2.read after ch2.close throws IOE");
            boolean fis2AvailClosed = false;
            try { fis2.available(); } catch (IOException expected) { fis2AvailClosed = true; }
            check(fis2AvailClosed, "fis2.available after ch2.close throws IOE");
        } finally {
            tmp.delete();
        }
    }

    public static void main(String[] args) throws Exception {
        testAccessibleObject();
        testFileInputStreamChannel();
        System.out.println("FR58_FR59_CHROME_OK");
    }
}
