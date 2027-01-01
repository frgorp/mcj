import java.nio.ByteBuffer;
import java.nio.CharBuffer;
import java.nio.DoubleBuffer;
import java.nio.FloatBuffer;
import java.nio.IntBuffer;
import java.nio.LongBuffer;
import java.nio.ReadOnlyBufferException;
import java.nio.ShortBuffer;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Comparator;
import java.util.IllegalFormatConversionException;
import java.util.IllegalFormatException;
import java.util.List;
import java.util.Map;
import java.util.MissingFormatArgumentException;
import java.util.MissingFormatWidthException;
import java.util.NavigableMap;
import java.util.NavigableSet;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.UnknownFormatConversionException;
import java.util.regex.Pattern;
import java.util.stream.IntStream;

public class Fr49EpRuntimeTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static void checkEq(Object actual, Object expected, String msg) {
        if (actual == null ? expected != null : !actual.equals(expected)) {
            throw new AssertionError("FAIL: " + msg + " expected=" + expected + " actual=" + actual);
        }
    }

    private static boolean doesItFormat(String fmt, List<Object> args) {
        try {
            String.format(fmt, args.toArray());
            return true;
        } catch (IllegalFormatException e) {
            return false;
        }
    }

    private static int usedArgs(String fmt, Object... args) {
        List<Object> list = Arrays.asList(args);
        return IntStream.rangeClosed(0, list.size())
                .filter(i -> doesItFormat(fmt, list.subList(0, i)))
                .findFirst()
                .orElse(0);
    }

    private static void testFormatExceptions() {
        // FormatStringValidation.extraFormatArguments pattern.
        checkEq(usedArgs("%s != %s", "a", "b"), 2, "2 args used");
        checkEq(usedArgs("%s != %s", "a", "b", "c"), 2, "2 of 3 used");
        checkEq(usedArgs("%s", "a", "b"), 1, "1 of 2 used");
        checkEq(usedArgs("plain", "a"), 0, "0 of 1 used");
        checkEq(usedArgs("%s %<s", "a"), 1, "relative prev arg");
        checkEq(usedArgs("%2$s %1$s", "a", "b"), 2, "explicit indexed args");
        checkEq(usedArgs("%% %n %s", "a"), 1, "escaped percent/newline do not consume");
        checkEq(usedArgs("%tY", 0L), 1, "datetime conversion consumes arg");

        // Null varargs array vs empty array vs array containing null.
        checkEq(String.format("%s", (Object[]) null), "null", "null varargs %s");
        checkEq(String.format("%s %d %s", (Object[]) null), "null null null", "null varargs multi");
        checkEq(String.format("%2$s", (Object[]) null), "null", "null varargs 2$");
        checkEq(String.format("%s", new Object[] {null}), "null", "array with null elem");
        checkEq(String.format("%s != %s", "a", "b"), "a != b", "valid format");

        // MissingFormatArgumentException (extends IllegalFormatException) + getFormatSpecifier.
        try {
            String.format("%s != %s", "a");
            throw new AssertionError("expected MissingFormatArgumentException");
        } catch (MissingFormatArgumentException e) {
            check(e instanceof IllegalFormatException, "mfae is IllegalFormatException");
            check(e instanceof IllegalArgumentException, "mfae is IAE");
            checkEq(e.getFormatSpecifier(), "%s", "mfae specifier");
            checkEq(e.getMessage(), "Format specifier '%s'", "mfae msg");
        }
        try {
            String.format("%2$s", "a");
            throw new AssertionError("expected MissingFormatArgumentException 2$");
        } catch (MissingFormatArgumentException e) {
            checkEq(e.getFormatSpecifier(), "%2$s", "mfae 2$ specifier");
        }
        try {
            String.format("%<s", "a");
            throw new AssertionError("expected MissingFormatArgumentException <");
        } catch (MissingFormatArgumentException e) {
            checkEq(e.getFormatSpecifier(), "%<s", "mfae < specifier");
        }
        try {
            String.format("%<s", (Object[]) null);
            throw new AssertionError("expected MissingFormatArgumentException < null");
        } catch (MissingFormatArgumentException e) {
            checkEq(e.getFormatSpecifier(), "%<s", "mfae < null specifier");
        }

        // IllegalFormatArgumentIndexException (%0$s) is an IllegalFormatException.
        try {
            String.format("%0$s", "a");
            throw new AssertionError("expected IllegalFormatException 0$");
        } catch (IllegalFormatException e) {
            check(e.getMessage() != null && e.getMessage().contains("0"), "0$ msg");
        }

        // UnknownFormatConversionException.
        try {
            String.format("%q", 1);
            throw new AssertionError("expected UnknownFormatConversionException");
        } catch (UnknownFormatConversionException e) {
            checkEq(e.getConversion(), "q", "ufce q");
            checkEq(e.getMessage(), "Conversion = 'q'", "ufce msg");
        }
        try {
            String.format("a%");
            throw new AssertionError("expected UnknownFormatConversionException %");
        } catch (UnknownFormatConversionException e) {
            checkEq(e.getConversion(), "%", "ufce trailing %");
        }
        try {
            String.format("a%10");
            throw new AssertionError("expected UnknownFormatConversionException 1");
        } catch (UnknownFormatConversionException e) {
            checkEq(e.getConversion(), "1", "ufce trailing 1");
        }

        // IllegalFormatConversionException.
        try {
            String.format("%d", "abc");
            throw new AssertionError("expected IllegalFormatConversionException");
        } catch (IllegalFormatConversionException e) {
            checkEq(e.getConversion(), 'd', "ifce conv");
            checkEq(e.getArgumentClass(), String.class, "ifce arg class");
        }
        try {
            String.format("%f", 42);
            throw new AssertionError("expected IllegalFormatConversionException %f int");
        } catch (IllegalFormatConversionException e) {
            checkEq(e.getConversion(), 'f', "ifce f conv");
            checkEq(e.getArgumentClass(), Integer.class, "ifce f class");
        }

        // MissingFormatWidthException.
        try {
            String.format("%-d", 1);
            throw new AssertionError("expected MissingFormatWidthException");
        } catch (MissingFormatWidthException e) {
            checkEq(e.getFormatSpecifier(), "%-d", "mfwe spec");
        }

        // Direct construction.
        MissingFormatArgumentException mfae = new MissingFormatArgumentException("%d");
        checkEq(mfae.getFormatSpecifier(), "%d", "ctor mfae");
        checkEq(mfae.getMessage(), "Format specifier '%d'", "ctor mfae msg");
    }

    private static void testNavigableSetAndMap() {
        // Test both small (flat sorted) and large (>64, RbTreeMap) TreeSet/TreeMap.
        for (int extra : new int[] {0, 80}) {
            TreeSet<Integer> ts = new TreeSet<>();
            for (int v : new int[] {10, 20, 30, 40, 50}) ts.add(v);
            for (int i = 0; i < extra; i++) ts.add(100 + i);

            // Replacements.checkOverlaps pattern: subSet(lo, false, hi, false)
            check(ts.subSet(20, false, 30, false).isEmpty(), "open empty " + extra);
            checkEq(new ArrayList<>(ts.subSet(20, false, 40, false)), Arrays.asList(30), "open 20..40 " + extra);
            checkEq(new ArrayList<>(ts.subSet(20, true, 40, false)), Arrays.asList(20, 30), "half-open [20,40) " + extra);
            checkEq(new ArrayList<>(ts.subSet(20, false, 40, true)), Arrays.asList(30, 40), "half-open (20,40] " + extra);
            checkEq(new ArrayList<>(ts.subSet(20, true, 40, true)), Arrays.asList(20, 30, 40), "closed [20,40] " + extra);

            // Equal bounds: only (true, true) contains the element; none throw IAE.
            check(ts.subSet(20, false, 20, false).isEmpty(), "eq (20,20) " + extra);
            check(ts.subSet(20, true, 20, false).isEmpty(), "eq [20,20) " + extra);
            check(ts.subSet(20, false, 20, true).isEmpty(), "eq (20,20] " + extra);
            checkEq(new ArrayList<>(ts.subSet(20, true, 20, true)), Arrays.asList(20), "eq [20,20] " + extra);
            check(ts.subSet(25, true, 25, true).isEmpty(), "eq missing [25,25] " + extra);

            // Via NavigableSet interface (headSet/tailSet/subSet/descendingSet).
            NavigableSet<Integer> ns = ts;
            checkEq(new ArrayList<>(ns.headSet(30, false)), Arrays.asList(10, 20), "headSet <30 " + extra);
            checkEq(new ArrayList<>(ns.headSet(30, true)), Arrays.asList(10, 20, 30), "headSet <=30 " + extra);
            checkEq(new ArrayList<>(ns.headSet(40, true).tailSet(20, false)), Arrays.asList(30, 40), "tailSet >20 " + extra);
            checkEq(new ArrayList<>(ns.headSet(40, true).tailSet(20, true)), Arrays.asList(20, 30, 40), "tailSet >=20 " + extra);
            checkEq(new ArrayList<>(ns.subSet(10, true, 30, true).descendingSet()), Arrays.asList(30, 20, 10), "descendingSet " + extra);
            check(ns.comparator() == null, "natural comparator null");

            // from > to throws IAE; null bound with natural ordering throws NPE.
            try {
                ts.subSet(40, true, 20, true);
                throw new AssertionError("expected IAE");
            } catch (IllegalArgumentException expected) {}
            try {
                ts.headSet(null, true);
                throw new AssertionError("expected NPE");
            } catch (NullPointerException expected) {}
            try {
                ts.subSet(null, true, 20, true);
                throw new AssertionError("expected NPE");
            } catch (NullPointerException expected) {}
        }

        // Custom comparator (reverse order) & descendingSet/comparator preservation.
        Comparator<Integer> rev = Comparator.reverseOrder();
        TreeSet<Integer> rts = new TreeSet<>(rev);
        rts.addAll(Arrays.asList(1, 2, 3, 4, 5));
        checkEq(rts.comparator(), rev, "custom comparator");
        checkEq(new ArrayList<>(rts.subSet(4, true, 2, false)), Arrays.asList(4, 3), "rev subSet");
        checkEq(new ArrayList<>(rts.descendingSet()), Arrays.asList(1, 2, 3, 4, 5), "rev descendingSet");

        // Unmodifiable NavigableSet preserves unmodifiability on subSet.
        NavigableSet<Integer> unmod = Collections.unmodifiableNavigableSet(new TreeSet<>(Arrays.asList(1, 2, 3)));
        NavigableSet<Integer> unmodSub = unmod.subSet(1, true, 3, false);
        checkEq(new ArrayList<>(unmodSub), Arrays.asList(1, 2), "unmod subSet");
        try {
            unmodSub.add(2);
            throw new AssertionError("expected UOE");
        } catch (UnsupportedOperationException expected) {}

        // NavigableMap interface ops (used by TreeRangeMap / TreeRangeSet).
        NavigableMap<Integer, String> nm = new TreeMap<>();
        nm.put(10, "a");
        nm.put(20, "b");
        nm.put(30, "c");
        nm.put(40, "d");
        checkEq(nm.lowerEntry(20).getKey(), 10, "lowerEntry 20");
        check(nm.lowerEntry(10) == null, "lowerEntry 10 null");
        checkEq(nm.floorEntry(20).getKey(), 20, "floorEntry 20");
        checkEq(nm.ceilingEntry(25).getKey(), 30, "ceilingEntry 25");
        checkEq(nm.higherEntry(20).getKey(), 30, "higherEntry 20");
        check(nm.higherEntry(40) == null, "higherEntry 40 null");
        checkEq(nm.lowerKey(20), 10, "lowerKey 20");
        checkEq(nm.floorKey(25), 20, "floorKey 25");
        checkEq(nm.ceilingKey(20), 20, "ceilingKey 20");
        checkEq(nm.higherKey(20), 30, "higherKey 20");
        checkEq(nm.firstEntry().getKey(), 10, "firstEntry");
        checkEq(nm.lastEntry().getKey(), 40, "lastEntry");
        checkEq(new ArrayList<>(nm.subMap(10, false, 40, true).keySet()), Arrays.asList(20, 30, 40), "nm subMap");
        checkEq(new ArrayList<>(nm.headMap(20, true).keySet()), Arrays.asList(10, 20), "nm headMap");
        checkEq(new ArrayList<>(nm.tailMap(20, false).keySet()), Arrays.asList(30, 40), "nm tailMap");
        checkEq(new ArrayList<>(nm.descendingKeySet()), Arrays.asList(40, 30, 20, 10), "nm descendingKeySet");
        checkEq(new ArrayList<>(nm.navigableKeySet().subSet(10, false, 40, false)), Arrays.asList(20, 30), "navKeySet subSet");
        checkEq(new ArrayList<>(nm.descendingKeySet().subSet(40, false, 10, false)), Arrays.asList(30, 20), "descKeySet subSet");

        // pollFirstEntry / pollLastEntry via NavigableMap.
        Map.Entry<Integer, String> pf = nm.pollFirstEntry();
        Map.Entry<Integer, String> pl = nm.pollLastEntry();
        checkEq(pf.getKey(), 10, "pollFirstEntry");
        checkEq(pl.getKey(), 40, "pollLastEntry");
        checkEq(nm.size(), 2, "nm size after polls");

        // Regex \Z bare trailing \r.
        check(Pattern.compile("(?<=^)a\\Z").matcher("a\r").find(), "\\Z before bare CR");
        check(Pattern.compile("(?<=^)a\\Z").matcher("a\r\n").find(), "\\Z before CRLF");
        check(Pattern.compile("(?<=^)a\\Z").matcher("a\n").find(), "\\Z before LF");
    }

    private static void testReadOnlyBuffers() {
        // 1. CharBuffer.wrap(char[]) -> asReadOnlyBuffer()
        char[] arr = new char[] {'a', 'b', 'c', 'd', 'e', 'f'};
        CharBuffer cb = CharBuffer.wrap(arr, 1, 4); // pos=1, lim=5, cap=6 ("bcde")
        cb.mark();
        cb.position(2); // "cde"
        CharBuffer ro = cb.asReadOnlyBuffer();
        check(!cb.isReadOnly() && cb.hasArray(), "parent writable");
        check(ro.isReadOnly() && !ro.hasArray() && !ro.isDirect(), "ro flags");
        checkEq(ro.position(), 2, "ro pos");
        checkEq(ro.limit(), 5, "ro lim");
        checkEq(ro.capacity(), 6, "ro cap");
        checkEq(ro.length(), 3, "ro length");
        checkEq(ro.toString(), "cde", "ro toString");
        checkEq(ro.charAt(0), 'c', "ro charAt(0)");
        checkEq(ro.charAt(2), 'e', "ro charAt(2)");

        // Independent mark/position/limit.
        ro.reset();
        checkEq(ro.position(), 1, "ro reset pos");
        checkEq(cb.position(), 2, "parent pos unchanged");
        ro.limit(4);
        checkEq(cb.limit(), 5, "parent lim unchanged");
        ro.position(2);

        // Shared content visibility when parent / backing array is mutated.
        cb.put(3, 'Z');
        checkEq(ro.toString(), "cZ", "ro sees parent mutation");
        checkEq(ro.get(3), 'Z', "ro.get sees parent mutation");

        // subSequence, slice, duplicate preserve read-only and reset mark on subSequence.
        CharBuffer sub = ro.subSequence(0, 1);
        check(sub.isReadOnly() && !sub.hasArray(), "sub read-only");
        checkEq(sub.toString(), "c", "sub toString");
        CharBuffer sl = ro.slice();
        check(sl.isReadOnly() && !sl.hasArray(), "slice read-only");
        checkEq(sl.toString(), "cZ", "slice toString");
        CharBuffer dup = ro.duplicate();
        check(dup.isReadOnly() && !dup.hasArray(), "dup read-only");
        checkEq(dup.toString(), "cZ", "dup toString");

        // Mutating ops and array/arrayOffset throw ReadOnlyBufferException on array-backed RO buffer.
        boolean threw;
        threw = false; try { ro.put('x'); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "ro.put(c)");
        threw = false; try { ro.put(0, 'x'); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "ro.put(i,c)");
        threw = false; try { ro.put(new char[] {'x'}); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "ro.put(char[])");
        threw = false; try { ro.put("x"); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "ro.put(String)");
        threw = false; try { ro.put(CharBuffer.wrap("x")); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "ro.put(CharBuffer)");
        threw = false; try { ro.compact(); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "ro.compact");
        threw = false; try { ro.array(); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "ro.array");
        threw = false; try { ro.arrayOffset(); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "ro.arrayOffset");

        // 2. CharBuffer.allocate(n) -> asReadOnlyBuffer()
        CharBuffer alloc = CharBuffer.allocate(4);
        alloc.put("hi");
        alloc.flip();
        CharBuffer allocRo = alloc.asReadOnlyBuffer();
        check(allocRo.isReadOnly() && !allocRo.hasArray(), "allocRo flags");
        checkEq(allocRo.toString(), "hi", "allocRo toString");
        alloc.put(0, 'H');
        checkEq(allocRo.toString(), "Hi", "allocRo sees mutation");

        // 3. CharBuffer.wrap(CharSequence) (e.g. StringBuilder) -> asReadOnlyBuffer()
        StringBuilder sb = new StringBuilder("class Final {}");
        CharBuffer csRo = CharBuffer.wrap(sb).asReadOnlyBuffer();
        check(csRo.isReadOnly() && !csRo.hasArray() && !csRo.isDirect(), "csRo flags");
        checkEq(csRo.toString(), "class Final {}", "csRo toString");
        checkEq(csRo.subSequence(6, 11).toString(), "Final", "csRo subSequence");
        threw = false; try { csRo.put('!'); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "csRo.put");
        threw = false;
        try { csRo.array(); } catch (ReadOnlyBufferException e) {
            throw new AssertionError("expected plain UOE, got ReadOnlyBufferException");
        } catch (UnsupportedOperationException e) { threw = true; }
        check(threw, "csRo.array throws UOE");

        // 4. ByteBuffer-backed CharBuffer view -> asReadOnlyBuffer() -> slice()/duplicate() stay read-only.
        ByteBuffer bb = ByteBuffer.allocate(8);
        CharBuffer view = bb.asCharBuffer();
        view.put(0, 'Q');
        check(!view.hasArray() && !view.isDirect() && !view.isReadOnly(), "view flags");
        CharBuffer viewRo = view.asReadOnlyBuffer();
        check(viewRo.isReadOnly() && !viewRo.hasArray() && !viewRo.isDirect(), "viewRo flags");
        check(viewRo.slice().isReadOnly(), "viewRo.slice stays read-only");
        check(viewRo.duplicate().isReadOnly(), "viewRo.duplicate stays read-only");
        checkEq(viewRo.get(0), 'Q', "viewRo.get(0)");
        threw = false; try { viewRo.slice().put(0, 'W'); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "viewRo.slice.put");
        threw = false;
        try { viewRo.array(); } catch (ReadOnlyBufferException e) {
            throw new AssertionError("expected plain UOE on viewRo.array");
        } catch (UnsupportedOperationException e) { threw = true; }
        check(threw, "viewRo.array throws UOE");

        // ByteBuffer direct + heap asReadOnlyBuffer & isDirect.
        ByteBuffer bbRo = bb.asReadOnlyBuffer();
        check(bbRo.isReadOnly() && !bbRo.hasArray() && !bbRo.isDirect(), "bbRo flags");
        threw = false; try { bbRo.array(); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "bbRo.array");
        threw = false; try { bbRo.arrayOffset(); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "bbRo.arrayOffset");
        ByteBuffer dirRo = ByteBuffer.allocateDirect(4).asReadOnlyBuffer();
        check(dirRo.isReadOnly() && !dirRo.hasArray() && dirRo.isDirect(), "dirRo flags");
        threw = false;
        try { dirRo.array(); } catch (ReadOnlyBufferException e) {
            throw new AssertionError("expected plain UOE on dirRo.array");
        } catch (UnsupportedOperationException e) { threw = true; }
        check(threw, "dirRo.array throws UOE");

        // 5. Sibling primitive buffers asReadOnlyBuffer().
        ShortBuffer sbRo = ShortBuffer.wrap(new short[] {7}).asReadOnlyBuffer();
        check(sbRo.isReadOnly() && !sbRo.hasArray() && sbRo.get(0) == 7, "ShortBuffer ro");
        threw = false; try { sbRo.put(0, (short) 8); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "ShortBuffer ro put");
        threw = false; try { sbRo.array(); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "ShortBuffer ro array");

        IntBuffer ib = IntBuffer.wrap(new int[] {11, 22});
        IntBuffer ibRo = ib.asReadOnlyBuffer();
        check(ibRo.isReadOnly() && !ibRo.hasArray() && !ibRo.isDirect() && ibRo.get(1) == 22, "IntBuffer ro");
        ib.put(1, 33);
        checkEq(ibRo.get(1), 33, "IntBuffer ro sees mutation");
        threw = false; try { ibRo.put(0, 9); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "IntBuffer ro put");
        threw = false; try { ibRo.array(); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "IntBuffer ro array");

        LongBuffer lbRo = LongBuffer.wrap(new long[] {99L}).asReadOnlyBuffer();
        check(lbRo.isReadOnly() && !lbRo.hasArray() && lbRo.get(0) == 99L, "LongBuffer ro");
        threw = false; try { lbRo.put(0, 1L); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "LongBuffer ro put");

        FloatBuffer fbRo = FloatBuffer.wrap(new float[] {1.5f}).asReadOnlyBuffer();
        check(fbRo.isReadOnly() && !fbRo.hasArray() && fbRo.get(0) == 1.5f, "FloatBuffer ro");
        threw = false; try { fbRo.put(0, 2.5f); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "FloatBuffer ro put");

        DoubleBuffer dbRo = DoubleBuffer.wrap(new double[] {2.5}).asReadOnlyBuffer();
        check(dbRo.isReadOnly() && !dbRo.hasArray() && dbRo.get(0) == 2.5, "DoubleBuffer ro");
        threw = false; try { dbRo.put(0, 3.5); } catch (ReadOnlyBufferException e) { threw = true; } check(threw, "DoubleBuffer ro put");
    }

    public static void main(String[] args) {
        testFormatExceptions();
        testNavigableSetAndMap();
        testReadOnlyBuffers();
        System.out.println("FR49_EP_RUNTIME_OK");
    }
}
