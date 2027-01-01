import java.io.ByteArrayInputStream;
import java.io.FilePermission;
import java.lang.invoke.MethodHandle;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.MethodType;
import java.lang.invoke.VarHandle;
import java.lang.reflect.Field;
import java.lang.reflect.TypeVariable;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.nio.file.FileSystem;
import java.nio.file.FileSystems;
import java.nio.file.spi.FileSystemProvider;
import java.time.Duration;
import java.time.Instant;
import java.time.LocalDateTime;
import java.util.AbstractMap;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Properties;
import java.util.Set;
import java.util.TreeMap;
import java.util.concurrent.ThreadLocalRandom;
import java.util.concurrent.atomic.AtomicIntegerFieldUpdater;
import java.util.concurrent.atomic.AtomicLongFieldUpdater;
import java.util.concurrent.atomic.AtomicReference;
import java.util.concurrent.atomic.AtomicReferenceFieldUpdater;
import java.util.concurrent.locks.LockSupport;
import java.util.concurrent.locks.ReentrantLock;
import java.util.function.Predicate;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import java.util.stream.IntStream;
import java.util.stream.Stream;
import sun.misc.Unsafe;

public class UnsafeVarHandleTest {
    static final class GenericHolder<K extends Comparable<K>, V extends List<? extends K>, C extends java.io.Serializable & Comparable<C>> {}

    static final class MhTarget {
        final String a;
        final String b;
        final boolean flag;
        public MhTarget(String a, String b, boolean flag) { this.a = a; this.b = b; this.flag = flag; }
    }

    static final class EntryOnlyMap extends AbstractMap<String, Integer> {
        private final Set<Entry<String, Integer>> es = Collections.singleton(new SimpleImmutableEntry<>("one", 1));
        @Override public Set<Entry<String, Integer>> entrySet() { return es; }
    }

    static final class Box {
        static int staticInt = 10;
        static long staticLong = 100L;
        static String staticStr = "s0";

        boolean z;
        byte b;
        char c;
        short s;
        volatile int iv;
        volatile long lv;
        volatile String rv;
        final int fromCtor;

        Box() {
            this.fromCtor = 999;
        }
    }

    static boolean allocTargetClinitRan;

    static final class AllocTarget {
        static { allocTargetClinitRan = true; }
        int ctorMarker;
        AllocTarget() { ctorMarker = 777; }
    }

    abstract static class AbstractBase {}
    interface SomeIface {}
    static class BaseWithArg {
        BaseWithArg() {}
        public BaseWithArg(String s) { if (s == null) throw new NullPointerException(); }
    }
    static final class SubNoArg extends BaseWithArg {
        public SubNoArg() {}
    }

    static final class Nested {
        static final AtomicReferenceFieldUpdater<Box, String> REF_UPD =
            AtomicReferenceFieldUpdater.newUpdater(Box.class, String.class, "rv");
        static final AtomicIntegerFieldUpdater<Box> INT_UPD =
            AtomicIntegerFieldUpdater.newUpdater(Box.class, "iv");
        static final AtomicLongFieldUpdater<Box> LONG_UPD =
            AtomicLongFieldUpdater.newUpdater(Box.class, "lv");
    }

    static final class SubImmEntry extends AbstractMap.SimpleImmutableEntry<String, String> {
        final String extra;
        SubImmEntry(String k, String v, String extra) { super(k, v); this.extra = extra; }
        @Override public String getKey() { return super.getKey(); }
        @Override public String getValue() { return super.getValue(); }
        @Override public String setValue(String v) { return super.setValue(v); }
    }

    static final class SubMutEntry extends AbstractMap.SimpleEntry<String, String> {
        final int tag;
        SubMutEntry(String k, String v, int tag) { super(k, v); this.tag = tag; }
    }

    static final class SubThreadLocal extends ThreadLocal<String> {
        final String prefix;
        SubThreadLocal(String prefix) { this.prefix = prefix; }
        @Override protected String initialValue() { return prefix + "-init"; }
    }

    static final class SubAtomicRef extends AtomicReference<String> {
        final int id;
        SubAtomicRef(String v, int id) { super(v); this.id = id; }
    }

    static final class SubLock extends ReentrantLock {
        final String name;
        SubLock(String name) { super(true); this.name = name; }
    }

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    @SuppressWarnings("removal")
    private static Unsafe getUnsafe() throws Exception {
        Field f = Unsafe.class.getDeclaredField("theUnsafe");
        f.setAccessible(true);
        return (Unsafe) f.get(null);
    }

    @SuppressWarnings("removal")
    public static void main(String[] args) throws Throwable {
        Unsafe u = getUnsafe();
        check(u != null, "theUnsafe non-null");

        // 1. allocateInstance: runs <clinit>, skips <init>, rejects abstract/interface/array
        check(!allocTargetClinitRan, "clinit not yet run");
        AllocTarget at = (AllocTarget) u.allocateInstance(AllocTarget.class);
        check(at != null && allocTargetClinitRan, "allocateInstance ran <clinit>");
        check(at.ctorMarker == 0, "allocateInstance skipped <init>");

        for (Class<?> bad : new Class<?>[] { AbstractBase.class, SomeIface.class, int[].class, int.class }) {
            boolean threw = false;
            try {
                u.allocateInstance(bad);
            } catch (InstantiationException ex) {
                threw = true;
            }
            check(threw, "allocateInstance rejects " + bad.getName());
        }

        // 2. Unsafe field access & CAS & getAndSet/Add
        Box box = new Box();
        long ivOff = u.objectFieldOffset(Box.class.getDeclaredField("iv"));
        long lvOff = u.objectFieldOffset(Box.class.getDeclaredField("lv"));
        long rvOff = u.objectFieldOffset(Box.class.getDeclaredField("rv"));
        u.putInt(box, ivOff, 5);
        check(u.getInt(box, ivOff) == 5 && box.iv == 5, "Unsafe put/getInt");
        check(u.compareAndSwapInt(box, ivOff, 5, 12) && box.iv == 12, "Unsafe casInt ok");
        check(!u.compareAndSwapInt(box, ivOff, 5, 99) && box.iv == 12, "Unsafe casInt fail");
        check(u.getAndAddInt(box, ivOff, 8) == 12 && box.iv == 20, "Unsafe getAndAddInt");
        check(u.getAndSetInt(box, ivOff, 3) == 20 && box.iv == 3, "Unsafe getAndSetInt");

        u.putLong(box, lvOff, 1000L);
        check(u.compareAndSwapLong(box, lvOff, 1000L, 2000L) && box.lv == 2000L, "Unsafe casLong");
        check(u.getAndAddLong(box, lvOff, 50L) == 2000L && box.lv == 2050L, "Unsafe getAndAddLong");

        u.putObject(box, rvOff, "a");
        check("a".equals(u.getObject(box, rvOff)), "Unsafe put/getObject");
        check(u.compareAndSwapObject(box, rvOff, "a", "b") && "b".equals(box.rv), "Unsafe casObject");
        check("b".equals(u.getAndSetObject(box, rvOff, "c")) && "c".equals(box.rv), "Unsafe getAndSetObject");

        // Static field base/offset
        Field sf = Box.class.getDeclaredField("staticInt");
        Object sbase = u.staticFieldBase(sf);
        long soff = u.staticFieldOffset(sf);
        check(sbase != null && u.getInt(sbase, soff) == 10, "Unsafe staticFieldBase/Offset get");
        u.putInt(sbase, soff, 77);
        check(Box.staticInt == 77, "Unsafe staticFieldBase/Offset put");

        // Off-heap memory
        long mem = u.allocateMemory(16);
        try {
            u.setMemory(null, mem, 16, (byte) 0x2A);
            check(u.getByte(mem) == 0x2A && u.getByte(mem + 15) == 0x2A, "Unsafe setMemory/getByte");
            u.putInt(mem, 0x11223344);
            u.putLong(mem + 8, 0x0102030405060708L);
            check(u.getInt(mem) == 0x11223344, "Unsafe off-heap int");
            check(u.getLong(mem + 8) == 0x0102030405060708L, "Unsafe off-heap long");
            byte[] dst = new byte[4];
            int bBase = u.arrayBaseOffset(byte[].class);
            u.copyMemory(null, mem, dst, bBase, 4);
            check(u.getInt(dst, (long) bBase) == 0x11223344, "Unsafe copyMemory");
            mem = u.reallocateMemory(mem, 32);
            check(u.getInt(mem) == 0x11223344, "Unsafe reallocateMemory preserves prefix");
        } finally {
            u.freeMemory(mem);
        }
        u.loadFence();
        u.storeFence();
        u.fullFence();

        // 3. Atomic*FieldUpdater (exercises Reflection.getCallerClass/getClassAccessFlags/areNestMates + jdk.internal.misc.Unsafe)
        check(Nested.INT_UPD.compareAndSet(box, 3, 42) && box.iv == 42, "AtomicIntegerFieldUpdater");
        check(Nested.INT_UPD.addAndGet(box, -2) == 40, "AtomicIntegerFieldUpdater addAndGet");
        check(Nested.LONG_UPD.incrementAndGet(box) == 2051L, "AtomicLongFieldUpdater");
        check(Nested.REF_UPD.compareAndSet(box, "c", "d") && "d".equals(Nested.REF_UPD.get(box)),
              "AtomicReferenceFieldUpdater");

        // 4. VarHandle: instance, static, sub-word, array, byteArrayView
        MethodHandles.Lookup lk = MethodHandles.lookup();
        MethodHandles.Lookup plk = MethodHandles.privateLookupIn(Box.class, lk);
        VarHandle vhI = plk.findVarHandle(Box.class, "iv", int.class);
        VarHandle vhL = plk.findVarHandle(Box.class, "lv", long.class);
        VarHandle vhR = plk.findVarHandle(Box.class, "rv", String.class);
        VarHandle vhZ = plk.findVarHandle(Box.class, "z", boolean.class);
        VarHandle vhB = plk.findVarHandle(Box.class, "b", byte.class);
        VarHandle vhC = plk.findVarHandle(Box.class, "c", char.class);
        VarHandle vhS = plk.findVarHandle(Box.class, "s", short.class);

        check((int) vhI.get(box) == 40, "VH get int");
        vhI.setRelease(box, 50);
        check((int) vhI.getAcquire(box) == 50, "VH setRelease/getAcquire");
        check(vhI.compareAndSet(box, 50, 60) && (int) vhI.getVolatile(box) == 60, "VH cas int");
        check((int) vhI.compareAndExchange(box, 99, 70) == 60, "VH cae int fail");
        check((int) vhI.getAndAdd(box, 5) == 60 && (int) vhI.getOpaque(box) == 65, "VH getAndAdd");
        check((int) vhI.getAndBitwiseOr(box, 2) == 65 && box.iv == 67, "VH getAndBitwiseOr");
        check((int) vhI.getAndBitwiseAnd(box, 0x0F) == 67 && box.iv == 3, "VH getAndBitwiseAnd");
        check((int) vhI.getAndBitwiseXor(box, 5) == 3 && box.iv == 6, "VH getAndBitwiseXor");

        vhL.setOpaque(box, 500L);
        check(vhL.weakCompareAndSet(box, 500L, 600L) && (long) vhL.getVolatile(box) == 600L, "VH weakCas long");
        check("d".equals((String) vhR.getAndSet(box, "e")) && "e".equals((String) vhR.getAcquire(box)), "VH ref getAndSet");

        vhZ.set(box, true);
        vhB.set(box, (byte) -7);
        vhC.set(box, '\u00E9');
        vhS.set(box, (short) -300);
        check(box.z && box.b == -7 && box.c == '\u00E9' && box.s == -300, "VH sub-word write");
        check((boolean) vhZ.get(box) && (byte) vhB.get(box) == -7 &&
              (char) vhC.get(box) == '\u00E9' && (short) vhS.get(box) == -300, "VH sub-word read");

        VarHandle vhSI = lk.findStaticVarHandle(Box.class, "staticInt", int.class);
        check((int) vhSI.get() == 77, "VH static get");
        vhSI.setVolatile(88);
        check(Box.staticInt == 88 && vhSI.compareAndSet(88, 99), "VH static cas");
        VarHandle vhSR = lk.findStaticVarHandle(Box.class, "staticStr", String.class);
        check("s0".equals((String) vhSR.getAndSet("s1")) && "s1".equals(Box.staticStr), "VH static ref");

        VarHandle vhArr = MethodHandles.arrayElementVarHandle(String[].class);
        String[] sarr = new String[] { "x", "y" };
        check("x".equals((String) vhArr.getVolatile(sarr, 0)), "VH arr getVolatile");
        vhArr.setRelease(sarr, 1, "z");
        check("z".equals((String) vhArr.getAcquire(sarr, 1)), "VH arr setRelease");
        check(vhArr.compareAndSet(sarr, 0, "x", "w") && "w".equals(sarr[0]), "VH arr cas");

        VarHandle vhBe = MethodHandles.byteArrayViewVarHandle(int[].class, ByteOrder.BIG_ENDIAN);
        VarHandle vhLe = MethodHandles.byteArrayViewVarHandle(int[].class, ByteOrder.LITTLE_ENDIAN);
        byte[] raw = new byte[8];
        vhBe.set(raw, 1, 0x01020304);
        check(raw[1] == 1 && raw[2] == 2 && raw[3] == 3 && raw[4] == 4, "VH byteArrayView BE write");
        check((int) vhBe.get(raw, 1) == 0x01020304, "VH byteArrayView BE read");
        check((int) vhLe.get(raw, 1) == 0x04030201, "VH byteArrayView LE read");

        boolean oob = false;
        try { Object ignored = vhArr.get(sarr, 2); check(ignored == null, "unreachable"); } catch (ArrayIndexOutOfBoundsException ex) { oob = true; }
        check(oob, "VH arr OOB");
        boolean cce = false;
        try { vhArr.set(sarr, 0, (Object) Integer.valueOf(1)); } catch (ClassCastException ex) { cce = true; }
        check(cce, "VH String[] CCE");
        VarHandle vhObjArr = MethodHandles.arrayElementVarHandle(Object[].class);
        boolean ase = false;
        try { vhObjArr.set((Object[]) sarr, 0, (Object) Integer.valueOf(1)); } catch (ArrayStoreException ex) { ase = true; }
        check(ase, "VH Object[] ASE on String[]");
        VarHandle.fullFence();
        VarHandle.acquireFence();
        VarHandle.releaseFence();

        // 5. LockSupport (pre-unpark permit, blocker, cross-thread unpark)
        Thread self = Thread.currentThread();
        LockSupport.unpark(self);
        LockSupport.park(); // must consume permit and return immediately
        LockSupport.setCurrentBlocker("blk");
        check("blk".equals(LockSupport.getBlocker(self)), "LockSupport set/getBlocker");
        LockSupport.setCurrentBlocker(null);
        check(LockSupport.getBlocker(self) == null, "LockSupport clear blocker");
        Thread waker = new Thread(() -> {
            try { Thread.sleep(15); } catch (InterruptedException ignored) {}
            LockSupport.unpark(self);
        });
        waker.start();
        LockSupport.park("waiting");
        waker.join();
        check(LockSupport.getBlocker(self) == null, "LockSupport blocker cleared after park");
        LockSupport.parkNanos(1_000_000L);

        // 6. ThreadLocalRandom
        ThreadLocalRandom tlr = ThreadLocalRandom.current();
        boolean uoe = false;
        try { tlr.setSeed(1L); } catch (UnsupportedOperationException ex) { uoe = true; }
        check(uoe, "TLR setSeed throws UOE");
        for (int i = 0; i < 32; i++) {
            int ri = tlr.nextInt(10, 20);
            check(ri >= 10 && ri < 20, "TLR nextInt range");
            long rl = tlr.nextLong(100L, 200L);
            check(rl >= 100L && rl < 200L, "TLR nextLong range");
            double rd = tlr.nextDouble(0.5, 1.5);
            check(rd >= 0.5 && rd < 1.5, "TLR nextDouble range");
        }
        check(!Double.isNaN(tlr.nextGaussian()), "TLR nextGaussian");

        // 7. StackWalker
        Optional<String> top = StackWalker.getInstance(StackWalker.Option.RETAIN_CLASS_REFERENCE)
            .walk(st -> st.map(StackWalker.StackFrame::getMethodName).findFirst());
        check(top.isPresent() && "main".equals(top.get()), "StackWalker walk finds main, got " + top);

        // 8. FilePermission & FileSystemProvider
        FilePermission fp = new FilePermission("/tmp/x", "read");
        check("/tmp/x".equals(fp.getName()) && "read".equals(fp.getActions()), "FilePermission");
        FileSystem defFs = FileSystems.getDefault();
        check("file".equals(defFs.provider().getScheme()), "FileSystem.provider file scheme");
        List<FileSystemProvider> provs = FileSystemProvider.installedProviders();
        boolean hasFile = false, hasJar = false, hasJrt = false;
        for (FileSystemProvider p : provs) {
            if ("file".equals(p.getScheme())) hasFile = true;
            if ("jar".equals(p.getScheme())) hasJar = true;
            if ("jrt".equals(p.getScheme())) hasJrt = true;
        }
        check(hasFile && hasJar && hasJrt, "installedProviders has file/jar/jrt");
        check(Map.of().isEmpty(), "ok");

        // 9. Subclassable C++ builtins (SimpleEntry, SimpleImmutableEntry, ThreadLocal, AtomicReference, ReentrantLock)
        SubImmEntry sie = new SubImmEntry("ek", "ev", "ex");
        check("ek".equals(sie.getKey()) && "ev".equals(sie.getValue()) && "ex".equals(sie.extra), "SubImmEntry");
        boolean immUoe = false;
        try { sie.setValue("nope"); } catch (UnsupportedOperationException e) { immUoe = true; }
        check(immUoe, "SubImmEntry.setValue throws UOE");

        SubMutEntry sme = new SubMutEntry("mk", "mv", 123);
        check("mv".equals(sme.setValue("mv2")) && "mv2".equals(sme.getValue()) && sme.tag == 123, "SubMutEntry");

        SubThreadLocal stl = new SubThreadLocal("p");
        check("p-init".equals(stl.get()), "SubThreadLocal.initialValue");
        stl.set("p-set");
        check("p-set".equals(stl.get()), "SubThreadLocal.set");

        SubAtomicRef sar = new SubAtomicRef("ar0", 7);
        check(sar.compareAndSet("ar0", "ar1") && "ar1".equals(sar.get()) && sar.id == 7, "SubAtomicRef");

        SubLock sl = new SubLock("seg0");
        sl.lock();
        try {
            check(sl.isHeldByCurrentThread() && "seg0".equals(sl.name), "SubLock");
        } finally {
            sl.unlock();
        }
        // Exercise GC tracing & dtor sweep of subclassed builtins
        for (int i = 0; i < 64; i++) {
            SubLock tmpL = new SubLock("t" + i);
            tmpL.lock();
            tmpL.unlock();
        }
        System.gc();
        check("ek".equals(sie.getKey()) && "ev".equals(sie.getValue()) && "ex".equals(sie.extra), "SubImmEntry post-GC");
        check("ar1".equals(sar.get()), "SubAtomicRef post-GC");

        // 10. Stage 2 runtime extras: TypeVariable, Properties escapes, regex, lazy Stream, Collectors,
        //     Optional, MethodHandle.invoke (ctor), AbstractMap keySet/values, Spliterator, java.time
        TypeVariable<?>[] tvs = GenericHolder.class.getTypeParameters();
        check(tvs.length == 3 && "K".equals(tvs[0].getName()) && "V".equals(tvs[1].getName()) && "C".equals(tvs[2].getName()),
              "Class.getTypeParameters nested/interface bounds");
        TypeVariable<?>[] etvs = Enum.class.getTypeParameters();
        check(etvs.length == 1 && "E".equals(etvs[0].getName()), "Enum.getTypeParameters");
        check(Box.class.getTypeParameters().length == 0, "non-generic getTypeParameters");

        Properties props = new Properties();
        props.load(new ByteArrayInputStream("k1=a\\nb\\tc\\u0041\nk2=hello \\\n   world\n".getBytes(StandardCharsets.UTF_8)));
        check("a\nb\tcA".equals(props.getProperty("k1")), "Properties escapes");
        check("hello world".equals(props.getProperty("k2")), "Properties continuation");

        Pattern pAnc = Pattern.compile("^?!(now)");
        check(pAnc.matcher("!now").matches() && !pAnc.matcher("now").matches(), "Pattern ^? anchor");
        check(Pattern.compile(".*(?i:fail).*").asMatchPredicate().test("xxFaIlzz"), "Pattern (?i:...) + asMatchPredicate");
        check(Pattern.compile("\\R").matcher("a\nb").find(), "Pattern \\R");

        List<Integer> nums = Stream.iterate(0, i -> i + 1)
                .filter(i -> i % 2 == 0).map(i -> i * 10).skip(1).takeWhile(i -> i < 60)
                .collect(Collectors.toList());
        check(nums.equals(Arrays.asList(20, 40)), "lazy Stream.iterate/filter/map/skip/takeWhile");
        List<Integer> lim = Stream.iterate(1, i -> i * 2).limit(4).toList();
        check(lim.equals(Arrays.asList(1, 2, 4, 8)), "lazy Stream.iterate/limit");
        check(IntStream.of(2, 4, 6).allMatch(i -> i % 2 == 0) && IntStream.of(1, 3).noneMatch(i -> i % 2 == 0), "IntStream match");

        int sz = Stream.of("a", "bb", "ccc").collect(Collectors.collectingAndThen(Collectors.mapping(String::length, Collectors.toList()), List::size));
        check(sz == 3, "Collectors.collectingAndThen + mapping");
        Map<Boolean, List<String>> part = Stream.of("a", "bb", "c").collect(Collectors.partitioningBy(x -> x.length() == 1));
        check(part.get(true).size() == 2 && part.get(false).size() == 1, "Collectors.partitioningBy");
        Map<String, Integer> tm = Stream.of("a", "b", "a").collect(Collectors.toMap(x -> x, x -> 1, Integer::sum, TreeMap::new));
        check(tm instanceof TreeMap && tm.get("a") == 2 && tm.get("b") == 1, "Collectors.toMap 4-arg");
        Map<Integer, Long> gb = Stream.of("a", "b", "cc").collect(Collectors.groupingBy(String::length, TreeMap::new, Collectors.counting()));
        check(gb instanceof TreeMap && gb.get(1) == 2L && gb.get(2) == 1L, "Collectors.groupingBy 3-arg");
        check(Stream.concat(Stream.of("x"), Stream.ofNullable(null)).toList().equals(List.of("x")), "Stream.concat + ofNullable");
        check(Predicate.isEqual("hi").test("hi") && Predicate.isEqual(null).test(null), "Predicate.isEqual");

        check("alt".equals(Optional.<String>empty().or(() -> Optional.of("alt")).get()), "Optional.or");
        check(Optional.of("z").stream().toList().equals(List.of("z")), "Optional.stream");
        int[] flag = new int[1];
        Optional.<String>empty().ifPresentOrElse(x -> flag[0] = 1, () -> flag[0] = 2);
        check(flag[0] == 2, "Optional.ifPresentOrElse");

        MethodHandle mh = MethodHandles.lookup().findConstructor(
                MhTarget.class, MethodType.methodType(void.class, String.class, String.class, boolean.class));
        MhTarget mt = (MhTarget) mh.invoke("u", "v", true);
        check(mt != null && "u".equals(mt.a) && "v".equals(mt.b) && mt.flag, "MethodHandle.invoke ctor");

        EntryOnlyMap eom = new EntryOnlyMap();
        check(eom.keySet().equals(Set.of("one")) && eom.values().size() == 1, "AbstractMap keySet/values fallback");
        check(java.util.Spliterators.spliterator(Arrays.asList("a", "b", "c"), 0).getExactSizeIfKnown() == 3L, "Spliterator.getExactSizeIfKnown (sized)");
        check(java.util.Spliterators.spliterator(new String[]{"a", "b", "c", "d"}, 1, 3, 0).getExactSizeIfKnown() == 2L, "Spliterator.getExactSizeIfKnown (array slice)");
        check(java.util.Spliterators.spliteratorUnknownSize(Arrays.asList("a", "b", "c").iterator(), 0).getExactSizeIfKnown() == -1L, "Spliterator.getExactSizeIfKnown (unsized)");

        check(Instant.EPOCH.getEpochSecond() == 0L && Instant.MIN.getEpochSecond() < 0L && Instant.MAX.getEpochSecond() > 0L, "Instant constants");
        check(LocalDateTime.MIN.getYear() == -999999999 && LocalDateTime.MAX.getYear() == 999999999, "LocalDateTime constants");
        check(Duration.ofDays(2).getSeconds() == 172800L && Duration.ofHours(1).getSeconds() == 3600L && Duration.ofMinutes(3).getSeconds() == 180L, "Duration helpers");
        check(System.Logger.Level.valueOf("WARNING") == System.Logger.Level.WARNING && System.Logger.Level.INFO.getSeverity() == 800, "System.Logger.Level");
        check(Objects.equals(Stream.of("a", "b").dropWhile("a"::equals).toList(), List.of("b")), "Stream.dropWhile");

        // 11. Audit regressions: VarHandle guards (H1), LockSupport overflow (M1),
        //     Lookup.findConstructor (M2), Unsafe subword field widening (M3),
        //     java.time overflow/range (M4).
        testAuditRegressions();

        System.out.println("UNSAFE_VARHANDLE_OK");
    }

    @SuppressWarnings("removal")
    private static void testAuditRegressions() throws Throwable {
        MethodHandles.Lookup lkp = MethodHandles.lookup();
        VarHandle ivVh = lkp.findVarHandle(Box.class, "iv", int.class);
        VarHandle rvVh = lkp.findVarHandle(Box.class, "rv", String.class);
        VarHandle finVh = lkp.findVarHandle(Box.class, "fromCtor", int.class);
        VarHandle stIntVh = lkp.findStaticVarHandle(Box.class, "staticInt", int.class);
        VarHandle stStrVh = lkp.findStaticVarHandle(Box.class, "staticStr", String.class);
        VarHandle intArrVh = MethodHandles.arrayElementVarHandle(int[].class);
        VarHandle strArrVh = MethodHandles.arrayElementVarHandle(String[].class);
        VarHandle beIntVh = MethodHandles.byteArrayViewVarHandle(int[].class, ByteOrder.BIG_ENDIAN);
        VarHandle beLongVh = MethodHandles.byteArrayViewVarHandle(long[].class, ByteOrder.BIG_ENDIAN);
        Box box = new Box();

        // H1: wrong kind / receiver / array / store type / slot category / final / findVarHandle type
        boolean threw = false;
        try { int r = (int) intArrVh.get((Object) box); if (r == -99999) System.out.print(""); }
        catch (RuntimeException expected) { threw = true; }
        check(threw, "VH array handle rejected 1-arg get");

        threw = false;
        try { int r = (int) stIntVh.get((Object) box); if (r == -99999) System.out.print(""); }
        catch (RuntimeException expected) { threw = true; }
        check(threw, "VH static handle rejected 1-arg get");

        threw = false;
        try { int r = (int) ivVh.get((Object) "not-a-box"); if (r == -99999) System.out.print(""); }
        catch (ClassCastException expected) { threw = true; }
        check(threw, "VH wrong receiver throws CCE");

        threw = false;
        try { int r = (int) intArrVh.get((Object) new byte[4], 0); if (r == -99999) System.out.print(""); }
        catch (ClassCastException expected) { threw = true; }
        check(threw, "VH int[] handle rejected byte[]");

        threw = false;
        try { String r = (String) strArrVh.get((Object) new Integer[2], 0); if (r == "") System.out.print(""); }
        catch (ClassCastException expected) { threw = true; }
        check(threw, "VH String[] handle rejected Integer[]");

        threw = false;
        try { int r = (int) beIntVh.get((Object) new int[2], 0); if (r == -99999) System.out.print(""); }
        catch (ClassCastException expected) { threw = true; }
        check(threw, "VH byteArrayView rejected int[]");

        threw = false;
        try { rvVh.set(box, (Object) Integer.valueOf(7)); }
        catch (ClassCastException expected) { threw = true; }
        check(threw, "VH ref field set wrong type throws CCE");

        threw = false;
        try { rvVh.compareAndSet(box, box.rv, (Object) Integer.valueOf(7)); }
        catch (ClassCastException expected) { threw = true; }
        check(threw, "VH ref field CAS wrong type throws CCE");

        threw = false;
        try { stStrVh.set((Object) Integer.valueOf(7)); }
        catch (ClassCastException expected) { threw = true; }
        check(threw, "VH static ref field set wrong type throws CCE");

        threw = false;
        try { String r = (String) ivVh.get(box); if (r == "") System.out.print(""); }
        catch (RuntimeException expected) { threw = true; }
        check(threw, "VH int field rejected ref get");

        threw = false;
        try { ivVh.compareAndSet(box, 0L, 1L); }
        catch (RuntimeException expected) { threw = true; }
        check(threw, "VH int field rejected long CAS");

        check((int) finVh.get(box) == 999, "VH final field get");
        threw = false;
        try { finVh.set(box, 123); }
        catch (UnsupportedOperationException expected) { threw = true; }
        check(threw, "VH final field set throws UOE");

        threw = false;
        try { lkp.findVarHandle(Box.class, "iv", long.class); }
        catch (NoSuchFieldException expected) { threw = true; }
        check(threw, "findVarHandle rejects mismatched primitive type");

        threw = false;
        try { lkp.findVarHandle(Box.class, "rv", Object.class); }
        catch (NoSuchFieldException expected) { threw = true; }
        check(threw, "findVarHandle rejects mismatched ref type");

        byte[] viewBuf = new byte[16];
        beIntVh.set(viewBuf, 0, 0x01020304);
        check((int) beIntVh.get(viewBuf, 0) == 0x01020304, "VH BE int plain get");
        for (int off : new int[]{0, 1}) {
            threw = false;
            try { beIntVh.compareAndSet(viewBuf, off, 0, 1); }
            catch (UnsupportedOperationException expected) { threw = true; }
            check(threw, "VH BE int view CAS throws UOE at off=" + off);
        }
        for (int off : new int[]{0, 4}) {
            threw = false;
            try { beLongVh.compareAndSet(viewBuf, off, 0L, 1L); }
            catch (UnsupportedOperationException expected) { threw = true; }
            check(threw, "VH BE long view CAS throws UOE at off=" + off);
        }
        int[] ia = new int[]{10, 20};
        check(intArrVh.compareAndSet(ia, 0, 10, 30) && ia[0] == 30, "VH int[] CAS");
        VarHandle byteArrVh = MethodHandles.arrayElementVarHandle(byte[].class);
        threw = false;
        try { byteArrVh.compareAndSet(new byte[4], 0, 0, 1); }
        catch (RuntimeException expected) { threw = true; }
        check(threw, "VH byte[] rejected 32-bit int CAS");

        // M1: LockSupport extreme deadlines must not overflow and return immediately
        LockSupport.parkUntil(Long.MIN_VALUE);
        long[] waitedMs = new long[2];
        Thread pt1 = new Thread(() -> {
            long t0 = System.nanoTime();
            LockSupport.parkNanos(Long.MAX_VALUE);
            waitedMs[0] = (System.nanoTime() - t0) / 1_000_000L;
        });
        pt1.start();
        Thread.sleep(50);
        LockSupport.unpark(pt1);
        pt1.join(5000);
        check(waitedMs[0] >= 25, "parkNanos(MAX_VALUE) did not overflow-return (" + waitedMs[0] + "ms)");

        Thread pt2 = new Thread(() -> {
            long t0 = System.nanoTime();
            LockSupport.parkUntil(Long.MAX_VALUE);
            waitedMs[1] = (System.nanoTime() - t0) / 1_000_000L;
        });
        pt2.start();
        Thread.sleep(50);
        LockSupport.unpark(pt2);
        pt2.join(5000);
        check(waitedMs[1] >= 25, "parkUntil(MAX_VALUE) did not overflow-return (" + waitedMs[1] + "ms)");

        // M2: findConstructor must not inherit superclass ctors or accept non-instantiable types
        check(new BaseWithArg("ok") != null, "keep BaseWithArg(String) reachable");
        check(lkp.findConstructor(SubNoArg.class, MethodType.methodType(void.class)).invoke() instanceof SubNoArg,
              "findConstructor finds declared SubNoArg()");
        threw = false;
        try { lkp.findConstructor(SubNoArg.class, MethodType.methodType(void.class, String.class)); }
        catch (NoSuchMethodException expected) { threw = true; }
        check(threw, "findConstructor rejects inherited ctor");

        for (Class<?> bad : new Class<?>[]{SomeIface.class, int[].class, int.class}) {
            threw = false;
            try { lkp.findConstructor(bad, MethodType.methodType(void.class)); }
            catch (NoSuchMethodException expected) { threw = true; }
            check(threw, "findConstructor rejects " + bad.getName());
        }
        threw = false;
        try {
            MethodHandle amh = lkp.findConstructor(AbstractBase.class, MethodType.methodType(void.class));
            Object inst = amh.invoke();
            if (inst != null) throw new AssertionError("instantiated abstract class");
        } catch (InstantiationException | NoSuchMethodException expected) { threw = true; }
        check(threw, "findConstructor/invoke rejects abstract class");

        // M3: Unsafe subword instance-field writes sign/zero-extend the full i32 slot
        Unsafe u = getUnsafe();
        long bOff = u.objectFieldOffset(Box.class.getDeclaredField("b"));
        long sOff = u.objectFieldOffset(Box.class.getDeclaredField("s"));
        long cOff = u.objectFieldOffset(Box.class.getDeclaredField("c"));
        long zOff = u.objectFieldOffset(Box.class.getDeclaredField("z"));
        u.putByte(box, bOff, (byte) -1);
        check(box.b == -1 && ((int) box.b) == -1, "Unsafe putByte -1 sign-extended");
        u.putByte(box, bOff, (byte) 5);
        check(box.b == 5 && ((int) box.b) == 5, "Unsafe putByte 5 clears high bytes");
        u.putShort(box, sOff, (short) -1);
        check(box.s == -1 && ((int) box.s) == -1, "Unsafe putShort -1 sign-extended");
        u.putShort(box, sOff, (short) 5);
        check(box.s == 5 && ((int) box.s) == 5, "Unsafe putShort 5 clears high bytes");
        u.putChar(box, cOff, '\uFFFF');
        check(box.c == '\uFFFF' && ((int) box.c) == 0xFFFF, "Unsafe putChar 0xFFFF");
        u.putChar(box, cOff, 'A');
        check(box.c == 'A', "Unsafe putChar A");
        u.putBoolean(box, zOff, true);
        check(box.z, "Unsafe putBoolean true");
        u.putBoolean(box, zOff, false);
        check(!box.z, "Unsafe putBoolean false");
        byte[] ba = new byte[]{0, 0x22, 0x33, 0x44};
        u.putByte(ba, u.arrayBaseOffset(byte[].class), (byte) -1);
        check(ba[0] == -1 && ba[1] == 0x22 && ba[2] == 0x33 && ba[3] == 0x44, "Unsafe putByte array stays 1-byte");

        // M4: java.time overflow/range checks
        Instant iMin = Instant.ofEpochSecond(0, 1).minusNanos(Long.MIN_VALUE);
        check(iMin.getEpochSecond() == 9223372036L && iMin.getNano() == 854775809, "Instant.minusNanos(MIN_VALUE)");
        threw = false;
        try { Instant.MAX.minusNanos(-1L); }
        catch (java.time.DateTimeException expected) { threw = true; }
        check(threw, "Instant.MAX.minusNanos(-1) throws DTE");
        threw = false;
        try { Instant.MIN.minusNanos(1L); }
        catch (java.time.DateTimeException expected) { threw = true; }
        check(threw, "Instant.MIN.minusNanos(1) throws DTE");

        LocalDateTime ldt0 = LocalDateTime.of(2020, 1, 1, 0, 0);
        for (int k = 0; k < 4; k++) {
            threw = false;
            try {
                if (k == 0) ldt0.plusSeconds(Long.MAX_VALUE);
                else if (k == 1) ldt0.plusDays(Long.MAX_VALUE);
                else if (k == 2) ldt0.plusHours(Long.MAX_VALUE);
                else ldt0.plusMinutes(Long.MAX_VALUE);
            } catch (java.time.DateTimeException | ArithmeticException expected) { threw = true; }
            check(threw, "LocalDateTime.plus* overflow throws DTE/AE (k=" + k + ")");
        }

        // Builtin java.time jmod interfaces must work through reflection, aastore, and covariant arrays
        // on both the cold path and subsequent TLS assign-cache hits.
        Object instObj = Instant.EPOCH;
        Object ldtObj = ldt0;
        Object durObj = Duration.ofSeconds(1);
        for (int pass = 0; pass < 2; pass++) {
            check(java.time.temporal.TemporalAccessor.class.isInstance(instObj), "TemporalAccessor.isInstance(Instant) p=" + pass);
            check(java.time.temporal.Temporal.class.isInstance(instObj), "Temporal.isInstance(Instant) p=" + pass);
            check(java.time.temporal.TemporalAdjuster.class.isInstance(instObj), "TemporalAdjuster.isInstance(Instant) p=" + pass);
            check(!java.time.temporal.TemporalAmount.class.isInstance(instObj), "!TemporalAmount.isInstance(Instant) p=" + pass);
            check(!java.time.chrono.ChronoLocalDateTime.class.isInstance(instObj), "!ChronoLocalDateTime.isInstance(Instant) p=" + pass);
            check(java.time.chrono.ChronoLocalDateTime.class.isInstance(ldtObj), "ChronoLocalDateTime.isInstance(LDT) p=" + pass);
            check(java.time.temporal.TemporalAmount.class.isInstance(durObj), "TemporalAmount.isInstance(Duration) p=" + pass);
            check(!java.time.temporal.TemporalAccessor.class.isInstance(durObj), "!TemporalAccessor.isInstance(Duration) p=" + pass);
            check(!java.time.temporal.TemporalAccessor.class.isInstance("x"), "!TemporalAccessor.isInstance(String) p=" + pass);
            check(!int.class.isInstance("x"), "!int.class.isInstance(String) p=" + pass);
            check(java.time.temporal.TemporalAccessor.class.isAssignableFrom(Instant.class), "TemporalAccessor.isAssignableFrom(Instant) p=" + pass);
            check(java.time.temporal.TemporalAccessor.class.cast(instObj) == instObj, "TemporalAccessor.cast(Instant) p=" + pass);
            check(instObj instanceof java.time.temporal.TemporalAccessor, "Instant instanceof TemporalAccessor p=" + pass);
            check((java.time.temporal.TemporalAccessor) instObj == instObj, "checkcast TemporalAccessor p=" + pass);

            java.time.temporal.TemporalAccessor[] taArr = new java.time.temporal.TemporalAccessor[1];
            taArr[0] = Instant.EPOCH;
            Object[] taObjArr = taArr;
            taObjArr[0] = ldt0;
            check(taArr[0] == ldt0, "TemporalAccessor[] aastore LDT p=" + pass);
            threw = false;
            try { taObjArr[0] = durObj; }
            catch (ArrayStoreException expected) { threw = true; }
            check(threw, "TemporalAccessor[] rejects Duration p=" + pass);

            Object instArr = new Instant[]{Instant.EPOCH};
            Object strArr = new String[0];
            Object objArr = new Object[0];
            Object intArr = new int[0];
            Object nullObj = null;
            check(instArr instanceof java.time.temporal.TemporalAccessor[], "Instant[] instanceof TemporalAccessor[] p=" + pass);
            check(!(strArr instanceof java.time.temporal.TemporalAccessor[]), "!String[] instanceof TemporalAccessor[] p=" + pass);
            check(strArr instanceof Object[] && strArr instanceof Cloneable, "String[] covariance p=" + pass);
            check(!(objArr instanceof String[]), "!Object[] instanceof String[] p=" + pass);
            check(intArr instanceof Cloneable && intArr instanceof java.io.Serializable, "int[] interfaces p=" + pass);
            check(!(intArr instanceof Object[]), "!int[] instanceof Object[] p=" + pass);
            check(!(((Object) Integer.valueOf(1)) instanceof String), "!Integer instanceof String p=" + pass);
            check(!(nullObj instanceof String), "null instanceof String p=" + pass);
        }
    }
}
