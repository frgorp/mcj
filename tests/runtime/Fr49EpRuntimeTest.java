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

    public static void main(String[] args) {
        testFormatExceptions();
        testNavigableSetAndMap();
        System.out.println("FR49_EP_RUNTIME_OK");
    }
}
