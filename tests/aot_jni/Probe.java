package jni;

import java.nio.ByteBuffer;

/** Same bytecode and shared library on HotSpot and both AOT GC modes. */
public class Probe {
    int value;
    float fraction;
    Object ref;
    static long stamp;
    static double number;

    Probe(int v) { value = v; }
    int plus(int i) { return value + i; }
    static class Child extends Probe {
        Child(int v) { super(v); }
        @Override int plus(int i) { return super.plus(i) + 1; }
    }

    // Called only by C: --shake-methods must retain these callbacks.
    static double mix(long x, float y, double z) { return x + y * z; }
    static void fail() { throw new IllegalStateException("from java"); }

    static native int add(int a, int b);
    static native int registered(int x);
    static native void registerAgain(int count);
    static native void unbind();
    static native int café(int x);
    native int instance(int x);
    static native int over_load(int x);
    static native int over_load(String[] x);
    static native boolean zero_ov();
    static native boolean zero_ov(long x);
    static native boolean conflict_ov();
    static native boolean conflict_ov(long x);
    static native int short_bar(int x);
    static native byte narrow(byte b);
    static native short narrow(short s);
    static native char narrow(char c);
    static native boolean flip(boolean b);
    static native double product(float f, double d);
    static native float half(float f);
    static native long sum(byte[] bytes);
    static native void arrays(byte[] bytes, boolean aot);
    static native String strings(String s, boolean aot);
    static native Probe objects(Probe child);
    static native void exceptions(boolean aot);
    static native void raise();
    static native void save();
    static native Probe take();
    static native void thread();
    static native ByteBuffer direct(ByteBuffer bytes);
    static native void missing();

    static void check(boolean ok, String label) {
        if (!ok) throw new AssertionError(label);
    }

    public static void main(String[] args) {
        boolean aot = args[0].equals("aot");
        if (args.length == 2) Runtime.getRuntime().load(args[1]);
        else System.loadLibrary("probe");
        check(add(20, 22) == 42 && café(41) == 42, "short and Unicode names");
        check(registered(8) == 9 && new Probe(7).instance(5) == 12, "JNI_OnLoad/RegisterNatives");
        check(over_load(4) == 8 && over_load(new String[3]) == 3, "escaped overloads");
        check(zero_ov() && zero_ov(7) && !zero_ov(8) && short_bar(5) == 15, "0-arg overload and short fallback");
        if (aot) check(conflict_ov() && conflict_ov(7) && !conflict_ov(8), "overload before conflicting short");
        check(narrow((byte)-101) == -101 && narrow((short)-27001) == -27001 &&
              narrow('\uff12') == 0xff12 && flip(false) && !flip(true), "narrow ABI");
        check(product(1.5f, -3.25) == -4.875 && half(3.5f) == 1.75f, "FP ABI");
        byte[] bytes = {1, 2, 3};
        arrays(bytes, aot);
        check(bytes[1] == -7 && sum(bytes) == -3, "array writeback");
        String s = "A\0\u03bb\ud83d\ude00";
        check(s.equals(strings(s, aot)), "MUTF-8 round trip");
        Child child = new Child(40);
        Probe result = objects(child);
        check(result.value == -17 && result.fraction == 2.5f && result.ref == child &&
              stamp == 0x123456789L && number == -0.25, "fields");
        exceptions(aot);
        try {
            raise();
            throw new AssertionError("missing native exception");
        } catch (IllegalArgumentException e) {
            check("from native".equals(e.getMessage()), "ThrowNew");
        }
        save();
        System.gc();
        check(take().value == 1234, "global across GC");
        thread();
        ByteBuffer buf = ByteBuffer.allocateDirect(16);
        buf.put(3, (byte)42);
        ByteBuffer alias = direct(buf);
        check(alias.capacity() == 8 && alias.get(1) == 43 && buf.get(3) == 43, "direct read");
        alias.put(1, (byte)-2);
        check(buf.get(3) == -2, "direct alias");
        check(alias.duplicate().get(1) == -2 && !alias.hasArray(), "direct duplicate");
        alias.position(1);
        check(alias.slice().get(0) == -2, "direct slice");
        try {
            missing();
            throw new AssertionError("missing native resolved");
        } catch (UnsatisfiedLinkError expected) { }
        try {
            System.load("/mcj-no-such-library/libmissing.so");
            throw new AssertionError("missing library loaded");
        } catch (UnsatisfiedLinkError expected) { }
        registerAgain(1);
        check(registered(8) == 10, "replace cached function");
        unbind();
        try {
            registered(0);
            throw new AssertionError("binding survived UnregisterNatives");
        } catch (UnsatisfiedLinkError expected) { }
        System.out.println("JNI_OK");
    }
}
