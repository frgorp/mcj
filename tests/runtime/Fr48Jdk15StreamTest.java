import java.util.ArrayList;
import java.util.Arrays;
import java.util.Iterator;
import java.util.List;
import java.util.NoSuchElementException;
import java.util.Optional;
import java.util.OptionalInt;
import java.util.OptionalLong;
import java.util.PrimitiveIterator;
import java.util.Spliterator;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.stream.Collectors;
import java.util.stream.IntStream;
import java.util.stream.LongStream;
import java.util.stream.Stream;

public class Fr48Jdk15StreamTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static void checkEq(Object actual, Object expected, String msg) {
        if (actual == null ? expected != null : !actual.equals(expected)) {
            throw new AssertionError("FAIL: " + msg + " expected=" + expected + " actual=" + actual);
        }
    }

    private static void checkThrows(Class<? extends Throwable> exType, Runnable r, String msg) {
        try {
            r.run();
        } catch (Throwable t) {
            if (exType.isInstance(t)) return;
            throw new AssertionError("FAIL: " + msg + " wrong exception " + t.getClass().getName() + ": " + t.getMessage(), t);
        }
        throw new AssertionError("FAIL: " + msg + " expected " + exType.getName());
    }

    private static void testTranslateEscapes() {
        // No-backslash inputs (Javadoc only guarantees equal value, not identity).
        String empty = "";
        checkEq(empty.translateEscapes(), empty, "empty");
        String plain = "hello world 123 !@#";
        checkEq(plain.translateEscapes(), plain, "plain");
        String unicodePlain = "caf\u00e9 \uD83D\uDE00 \u0000 end";
        checkEq(unicodePlain.translateEscapes(), unicodePlain, "unicode plain");

        // Standard single-char escapes (JLS 3.10.6).
        checkEq("\\b\\t\\n\\f\\r\\s\\\"\\'\\\\".translateEscapes(),
                "\b\t\n\f\r \"'\\", "all standard escapes");
        checkEq("a\\nb".translateEscapes(), "a\nb", "embedded newline");
        checkEq("\\\\".translateEscapes(), "\\", "double backslash");
        checkEq("\\\\\\\\".translateEscapes(), "\\\\", "quad backslash");
        checkEq("\\\\n".translateEscapes(), "\\n", "escaped backslash before n");
        checkEq("\\s".translateEscapes(), " ", "space escape");

        // Octal escapes: 3 digits only if first digit is 0..3.
        checkEq("\\0".translateEscapes(), "\u0000", "octal 0");
        checkEq("\\7".translateEscapes(), "\u0007", "octal 7");
        checkEq("\\07".translateEscapes(), "\u0007", "octal 07");
        checkEq("\\007".translateEscapes(), "\u0007", "octal 007");
        checkEq("\\000".translateEscapes(), "\u0000", "octal 000");
        checkEq("\\40".translateEscapes(), " ", "octal 40");
        checkEq("\\040".translateEscapes(), " ", "octal 040");
        checkEq("\\0407".translateEscapes(), " 7", "octal 0407 stops at 3 digits");
        checkEq("\\377".translateEscapes(), "\u00ff", "octal 377");
        checkEq("\\3771".translateEscapes(), "\u00ff1", "octal 3771 stops at 3 digits");
        checkEq("\\400".translateEscapes(), " 0", "octal 400 takes 2 digits");
        checkEq("\\777".translateEscapes(), "?7", "octal 777 takes 2 digits");
        checkEq("\\08".translateEscapes(), "\u00008", "octal 08 stops before 8");
        checkEq("\\019".translateEscapes(), "\u00019", "octal 019 stops before 9");
        checkEq("\\78".translateEscapes(), "\u00078", "octal 78 stops before 8");
        checkEq("\\0a".translateEscapes(), "\u0000a", "octal 0a");

        // Line continuations.
        checkEq("\\\n".translateEscapes(), "", "line cont LF");
        checkEq("\\\r".translateEscapes(), "", "line cont CR");
        checkEq("\\\r\n".translateEscapes(), "", "line cont CRLF");
        checkEq("a\\\nb".translateEscapes(), "ab", "line cont LF mid");
        checkEq("a\\\rb".translateEscapes(), "ab", "line cont CR mid");
        checkEq("a\\\r\nb".translateEscapes(), "ab", "line cont CRLF mid");
        checkEq("a\\\n\nb".translateEscapes(), "a\nb", "line cont LF LF");
        checkEq("a\\\r\n\nb".translateEscapes(), "a\nb", "line cont CRLF LF");
        checkEq("a\\\r\rb".translateEscapes(), "a\rb", "line cont CR CR");
        checkEq("a\\\r\r\nb".translateEscapes(), "a\r\nb", "line cont CR CRLF");
        checkEq("a\\\n\rb".translateEscapes(), "a\rb", "line cont LF CR");
        checkEq("\\\n\\\r\n\\\r".translateEscapes(), "", "consecutive line conts");

        // Surrogate pairs, embedded NUL, and long string (>256 stack buffer).
        String sur = "\uD83D\uDE00\\t\u0000\\n\uD834\uDD1E";
        checkEq(sur.translateEscapes(), "\uD83D\uDE00\t\u0000\n\uD834\uDD1E", "surrogates and nul");
        StringBuilder sb = new StringBuilder();
        StringBuilder exp = new StringBuilder();
        for (int i = 0; i < 400; i++) {
            sb.append('x');
            exp.append('x');
        }
        sb.append("\\n\\377\\\r\ny");
        exp.append("\n\u00ffy");
        checkEq(sb.toString().translateEscapes(), exp.toString(), "long string heap buffer");

        // Invalid and truncated escapes -> IllegalArgumentException.
        String[] bad = {
            "\\", "abc\\", "\\\\\\", "\\a", "\\x41", "\\u0041", "\\8", "\\9",
            "\\ ", "\\v", "\\0\\x", "\\\\\t\\q"
        };
        for (String b : bad) {
            checkThrows(IllegalArgumentException.class, () -> b.translateEscapes(), "bad escape: " + b);
        }
    }

    private static void testIntStreamIterate() {
        // Basic infinite 2-arg iterate + limit/skip/takeWhile/dropWhile/filter/map.
        check(Arrays.equals(IntStream.iterate(0, i -> i + 1).limit(5).toArray(),
                new int[] {0, 1, 2, 3, 4}), "iterate limit 5");
        check(Arrays.equals(IntStream.iterate(10, i -> i + 2).skip(2).limit(3).toArray(),
                new int[] {14, 16, 18}), "iterate skip limit");
        check(Arrays.equals(IntStream.iterate(0, i -> i + 1).takeWhile(i -> i < 4).toArray(),
                new int[] {0, 1, 2, 3}), "iterate takeWhile");
        check(Arrays.equals(IntStream.iterate(0, i -> i + 1).dropWhile(i -> i < 3).limit(3).toArray(),
                new int[] {3, 4, 5}), "iterate dropWhile");
        check(Arrays.equals(IntStream.iterate(0, i -> i + 1).filter(i -> (i & 1) == 0).map(i -> i * 10).limit(4).toArray(),
                new int[] {0, 20, 40, 60}), "iterate filter map");

        // Strict laziness: limit(0) never calls f or hasNext; limit(1) never calls f.
        AtomicInteger calls = new AtomicInteger();
        AtomicInteger predCalls = new AtomicInteger();
        checkEq(IntStream.iterate(42, x -> { predCalls.incrementAndGet(); return true; },
                x -> { calls.incrementAndGet(); return x + 1; }).limit(0).count(), 0L, "limit 0 count");
        checkEq(calls.get(), 0, "limit 0 f calls");
        checkEq(predCalls.get(), 0, "limit 0 pred calls");

        check(Arrays.equals(IntStream.iterate(42, x -> { calls.incrementAndGet(); return x + 1; }).limit(1).toArray(),
                new int[] {42}), "limit 1 value");
        checkEq(calls.get(), 0, "limit 1 f calls");

        checkEq(IntStream.iterate(0, x -> { calls.incrementAndGet(); return x + 1; }).skip(5).limit(0).count(),
                0L, "skip 5 limit 0");
        checkEq(calls.get(), 0, "skip 5 limit 0 f calls");

        // 3-arg iterate: empty when hasNext(seed) is false; f never called.
        check(Arrays.equals(IntStream.iterate(5, x -> x < 5, x -> { calls.incrementAndGet(); return x + 1; }).toArray(),
                new int[0]), "3-arg empty");
        checkEq(calls.get(), 0, "3-arg empty f calls");
        check(Arrays.equals(IntStream.iterate(1, x -> x <= 4, x -> x + 1).toArray(),
                new int[] {1, 2, 3, 4}), "3-arg 1..4");
        checkEq(IntStream.iterate(0, x -> x < 1_000_000_000, x -> x + 1).limit(3).sum(), 3, "3-arg huge lazy");

        // sum (including wrap), count, min, max, forEach, forEachOrdered, findFirst, findAny.
        checkEq(IntStream.iterate(1, i -> i + 1).limit(10).sum(), 55, "sum 1..10");
        checkEq(IntStream.iterate(Integer.MAX_VALUE, i -> 1).limit(2).sum(), Integer.MIN_VALUE, "sum wrap");
        checkEq(IntStream.iterate(0, i -> i + 1).filter(i -> i % 3 == 0).limit(7).count(), 7L, "count 7");
        checkEq(IntStream.iterate(5, i -> i - 3).limit(4).min(), OptionalInt.of(-4), "min");
        checkEq(IntStream.iterate(5, i -> i - 3).limit(4).max(), OptionalInt.of(5), "max");
        check(IntStream.empty().min().isEmpty(), "empty min");
        check(IntStream.empty().max().isEmpty(), "empty max");
        checkEq(IntStream.of(99).findFirst(), OptionalInt.of(99), "of 1 findFirst");

        calls.set(0);
        checkEq(IntStream.iterate(7, i -> { calls.incrementAndGet(); return i + 1; }).findFirst(),
                OptionalInt.of(7), "infinite findFirst");
        checkEq(calls.get(), 0, "findFirst does not call f");
        checkEq(IntStream.iterate(0, i -> i + 1).filter(i -> i > 10 && i % 7 == 0).findFirst(),
                OptionalInt.of(14), "infinite filter findFirst");
        check(IntStream.iterate(0, i -> i < 5, i -> i + 1).filter(i -> i > 10).findFirst().isEmpty(),
                "3-arg filter findFirst empty");
        checkEq(IntStream.iterate(3, i -> i + 1).findAny(), OptionalInt.of(3), "findAny");

        List<Integer> seen = new ArrayList<>();
        IntStream.iterate(2, i -> i < 10, i -> i * 2).forEach(seen::add);
        checkEq(seen, Arrays.asList(2, 4, 8), "forEach");
        seen.clear();
        IntStream.iterate(1, i -> i + 1).limit(3).forEachOrdered(seen::add);
        checkEq(seen, Arrays.asList(1, 2, 3), "forEachOrdered");

        // Short-circuit anyMatch / allMatch / noneMatch on infinite stream.
        check(IntStream.iterate(0, i -> i + 1).anyMatch(i -> i == 5), "anyMatch");
        check(!IntStream.iterate(0, i -> i < 5, i -> i + 1).anyMatch(i -> i == 9), "anyMatch false");
        check(!IntStream.iterate(0, i -> i + 1).allMatch(i -> i < 5), "allMatch false");
        check(IntStream.empty().allMatch(i -> false), "empty allMatch");
        check(!IntStream.iterate(0, i -> i + 1).noneMatch(i -> i == 5), "noneMatch false");
        check(IntStream.empty().noneMatch(i -> true), "empty noneMatch");

        // boxed() and mapToObj() stay lazy on infinite and finite lazy IntStreams.
        checkEq(IntStream.iterate(0, i -> i + 1).boxed().limit(5).toList(),
                Arrays.asList(0, 1, 2, 3, 4), "boxed limit toList");
        checkEq(IntStream.iterate(0, i -> i + 1).boxed().filter(x -> x > 4).findFirst(),
                Optional.of(5), "boxed filter findFirst");
        checkEq(IntStream.iterate(0, i -> i < 4, i -> i + 1).boxed().collect(Collectors.toList()),
                Arrays.asList(0, 1, 2, 3), "3-arg boxed collect");
        checkEq(IntStream.iterate(0, i -> i + 1).limit(3).boxed().count(), 3L, "limit boxed count");
        checkEq(IntStream.iterate(1, i -> i + 1).mapToObj(i -> "v" + i).limit(3).toList(),
                Arrays.asList("v1", "v2", "v3"), "mapToObj limit toList");
        checkEq(IntStream.iterate(1, i -> i <= 2, i -> i + 1).mapToObj(i -> "k" + i).toList(),
                Arrays.asList("k1", "k2"), "3-arg mapToObj toList");
        List<String> feBoxed = new ArrayList<>();
        IntStream.iterate(0, i -> i < 3, i -> i + 1).mapToObj(i -> "#" + i).forEach(feBoxed::add);
        checkEq(feBoxed, Arrays.asList("#0", "#1", "#2"), "3-arg mapToObj forEach");
        Iterator<Integer> bit = IntStream.iterate(10, i -> i + 5).boxed().iterator();
        check(bit.hasNext() && bit.next() == 10 && bit.next() == 15, "boxed lazy iterator");
        checkEq(Stream.of(1, 2, 3).flatMap(n -> IntStream.iterate(0, i -> i < n, i -> i + 1).boxed()).toList(),
                Arrays.asList(0, 0, 1, 0, 1, 2), "flatMap lazy boxed int stream");

        // javac-like PrimitiveIterator.OfInt pattern + laziness + instanceof + exhaustion.
        calls.set(0);
        PrimitiveIterator.OfInt it = IntStream.iterate(0, i -> { calls.incrementAndGet(); return i + 1; }).iterator();
        check(it instanceof PrimitiveIterator.OfInt, "instanceof OfInt");
        check(it instanceof PrimitiveIterator<?, ?>, "instanceof PrimitiveIterator");
        check(it instanceof Iterator<?>, "instanceof Iterator");
        checkEq(calls.get(), 0, "iterator creation calls");
        List<String> params = Arrays.asList("T", "U", "V");
        List<String> indexed = params.stream().map(p -> p + ":" + it.nextInt()).collect(Collectors.toList());
        checkEq(indexed, Arrays.asList("T:0", "U:1", "V:2"), "javac rewriteTypeParams pattern");
        checkEq(calls.get(), 2, "nextInt pulled exactly 3 elements (2 f calls)");
        check(it.hasNext() && it.hasNext(), "hasNext idempotent");
        checkEq(calls.get(), 3, "hasNext called f once");
        checkEq(it.next(), Integer.valueOf(3), "covariant next()");
        Iterator<Integer> rawIt = it;
        checkEq(rawIt.next(), Integer.valueOf(4), "Iterator.next()");
        checkThrows(UnsupportedOperationException.class, it::remove, "iterator remove UOE");

        PrimitiveIterator.OfInt finIt = IntStream.iterate(1, i -> i <= 2, i -> i + 1).iterator();
        checkEq(finIt.nextInt(), 1, "finIt 1");
        check(finIt.hasNext(), "finIt hasNext 2");
        checkEq(finIt.nextInt(), 2, "finIt 2");
        check(!finIt.hasNext(), "finIt exhausted");
        checkThrows(NoSuchElementException.class, finIt::nextInt, "finIt NSEE");
        checkThrows(NoSuchElementException.class, finIt::next, "finIt boxed NSEE");

        List<Integer> rem = new ArrayList<>();
        PrimitiveIterator.OfInt remIt = IntStream.iterate(10, i -> i < 14, i -> i + 1).iterator();
        checkEq(remIt.nextInt(), 10, "remIt first");
        remIt.forEachRemaining((int v) -> rem.add(v));
        checkEq(rem, Arrays.asList(11, 12, 13), "forEachRemaining IntConsumer");

        // Spliterator on lazy bounded IntStream (both boxed and primitive IntConsumer).
        Spliterator.OfInt spl = IntStream.iterate(1, i -> i + 1).limit(3).spliterator();
        List<Integer> splItems = new ArrayList<>();
        while (spl.tryAdvance((Integer v) -> splItems.add(v))) {}
        checkEq(splItems, Arrays.asList(1, 2, 3), "spliterator boxed items");
        Spliterator.OfInt spl2 = IntStream.iterate(4, i -> i + 1).limit(2).spliterator();
        List<Integer> spl2Items = new ArrayList<>();
        while (spl2.tryAdvance((int v) -> spl2Items.add(v))) {}
        checkEq(spl2Items, Arrays.asList(4, 5), "spliterator primitive items");

        // Null checks, negative limit/skip, IllegalStateException on double consume/close.
        checkThrows(NullPointerException.class, () -> IntStream.iterate(0, null), "iterate null f");
        checkThrows(NullPointerException.class, () -> IntStream.iterate(0, null, i -> i + 1), "iterate3 null pred");
        checkThrows(NullPointerException.class, () -> IntStream.iterate(0, i -> true, null), "iterate3 null f");
        checkThrows(IllegalArgumentException.class, () -> IntStream.iterate(0, i -> i + 1).limit(-1), "limit -1");
        checkThrows(IllegalArgumentException.class, () -> IntStream.iterate(0, i -> i + 1).skip(-1), "skip -1");
        checkThrows(NullPointerException.class, () -> IntStream.of(1).filter(null), "filter null");
        checkThrows(NullPointerException.class, () -> IntStream.of(1).map(null), "map null");
        checkThrows(NullPointerException.class, () -> IntStream.of(1).takeWhile(null), "takeWhile null");
        checkThrows(NullPointerException.class, () -> IntStream.of(1).dropWhile(null), "dropWhile null");
        checkThrows(NullPointerException.class, () -> IntStream.of(1).forEach(null), "forEach null");
        checkThrows(NullPointerException.class, () -> IntStream.of(1).anyMatch(null), "anyMatch null");
        checkThrows(NullPointerException.class, () -> IntStream.of(1).allMatch(null), "allMatch null");
        checkThrows(NullPointerException.class, () -> IntStream.of(1).noneMatch(null), "noneMatch null");
        checkThrows(NullPointerException.class, () -> IntStream.of(1).mapToObj(null), "mapToObj null");

        IntStream consumed = IntStream.iterate(0, i -> i + 1);
        IntStream linked = consumed.limit(2);
        checkThrows(IllegalStateException.class, () -> consumed.limit(1), "double link ISE");
        checkEq(linked.sum(), 1, "linked sum");
        checkThrows(IllegalStateException.class, linked::sum, "double terminal ISE");
        IntStream closed = IntStream.of(1, 2);
        closed.close();
        closed.close(); // idempotent
        checkThrows(IllegalStateException.class, closed::count, "closed stream ISE");

        // GC churn inside lazy callbacks.
        int gcSum = IntStream.iterate(1000, i -> {
            if (i % 50 == 0) System.gc();
            String[] junk = new String[8];
            junk[0] = "item-" + i;
            return i + (junk[0].length() > 0 ? 1 : 0);
        }).filter(i -> (i & 1) == 0).map(i -> i - 1000).limit(100).sum();
        checkEq(gcSum, 9900, "gc churn sum");
    }

    private static void testLongStreamIterate() {
        long base = 1_000_000_000_000L;
        check(Arrays.equals(LongStream.iterate(base, x -> x + 1).limit(3).toArray(),
                new long[] {base, base + 1, base + 2}), "long iterate limit");
        check(Arrays.equals(LongStream.iterate(1L, x -> x < 10L, x -> x * 2L).toArray(),
                new long[] {1L, 2L, 4L, 8L}), "long iterate3");
        checkEq(LongStream.iterate(0L, x -> x + 1L).skip(5).filter(x -> x % 2 == 0).map(x -> x * 3).takeWhile(x -> x < 30).sum(),
                18L + 24L, "long pipeline sum");
        checkEq(LongStream.iterate(0L, x -> x + 1L).dropWhile(x -> x < 2).limit(2).count(), 2L, "long dropWhile");
        checkEq(LongStream.iterate(5L, x -> x - 2L).limit(3).min(), OptionalLong.of(1L), "long min");
        checkEq(LongStream.iterate(5L, x -> x - 2L).limit(3).max(), OptionalLong.of(5L), "long max");
        checkEq(LongStream.iterate(base, x -> x + 1L).findFirst(), OptionalLong.of(base), "long findFirst");
        check(LongStream.empty().findFirst().isEmpty(), "long empty findFirst");
        checkEq(LongStream.of(77L).sum(), 77L, "long of 1");
        checkEq(LongStream.of(10L, 20L).sum(), 30L, "long of arr");
        check(LongStream.iterate(0L, x -> x + 1L).anyMatch(x -> x == 4L), "long anyMatch");
        check(!LongStream.iterate(0L, x -> x + 1L).allMatch(x -> x < 4L), "long allMatch");
        check(!LongStream.iterate(0L, x -> x + 1L).noneMatch(x -> x == 4L), "long noneMatch");
        checkEq(LongStream.iterate(base, x -> x + 1L).boxed().limit(2).toList(),
                Arrays.asList(base, base + 1L), "long boxed");
        checkEq(LongStream.iterate(1L, x -> x + 1L).mapToObj(x -> "L" + x).limit(2).toList(),
                Arrays.asList("L1", "L2"), "long mapToObj");

        PrimitiveIterator.OfLong lit = LongStream.iterate(base, x -> x + 10L).iterator();
        check(lit instanceof PrimitiveIterator.OfLong, "instanceof OfLong");
        check(lit instanceof PrimitiveIterator<?, ?>, "OfLong instanceof PrimitiveIterator");
        check(lit instanceof Iterator<?>, "OfLong instanceof Iterator");
        checkEq(lit.nextLong(), base, "nextLong 0");
        checkEq(lit.next(), Long.valueOf(base + 10L), "OfLong next()");
        List<Long> lfe = new ArrayList<>();
        LongStream.iterate(1L, x -> x <= 3L, x -> x + 1L).forEach(lfe::add);
        checkEq(lfe, Arrays.asList(1L, 2L, 3L), "long forEach");

        // NPE / IAE / ISE
        checkThrows(NullPointerException.class, () -> LongStream.iterate(0L, null), "long iterate null f");
        checkThrows(IllegalArgumentException.class, () -> LongStream.iterate(0L, x -> x + 1L).limit(-1), "long limit -1");
        LongStream ls = LongStream.of(1L, 2L);
        checkEq(ls.count(), 2L, "long count");
        checkThrows(IllegalStateException.class, ls::count, "long double consume ISE");
    }

    private static void testStripIndent() {
        // Empty string identity fast path.
        String empty = "";
        check(empty.stripIndent() == empty, "stripIndent empty identity");

        // Single-line and plain inputs.
        checkEq("abc".stripIndent(), "abc", "single plain");
        checkEq("   abc".stripIndent(), "abc", "single leading");
        checkEq("abc   ".stripIndent(), "abc", "single trailing");
        checkEq("  abc  ".stripIndent(), "abc", "single both");
        checkEq("   ".stripIndent(), "", "single blank");
        checkEq("\t \u000B\f".stripIndent(), "", "single mixed blank");

        // optOut when ending with LF or CR (including CRLF).
        checkEq("\n".stripIndent(), "\n", "only LF");
        checkEq("\r".stripIndent(), "\n", "only CR");
        checkEq("\r\n".stripIndent(), "\n", "only CRLF");
        checkEq("\n\n".stripIndent(), "\n\n", "double LF");
        checkEq("\r\n\r".stripIndent(), "\n\n", "CRLF CR");
        checkEq("\r\n\n".stripIndent(), "\n\n", "CRLF LF");
        checkEq("\n\r".stripIndent(), "\n\n", "LF CR");
        checkEq("  a\n".stripIndent(), "  a\n", "optOut preserves leading");
        checkEq("  a  \n".stripIndent(), "  a\n", "optOut strips trailing");
        checkEq("  a  \r\n".stripIndent(), "  a\n", "optOut CRLF normalized");
        checkEq("  a  \r".stripIndent(), "  a\n", "optOut CR normalized");
        checkEq("   \n  a  \n   \n".stripIndent(), "\n  a\n\n", "optOut blank lines cleared");
        checkEq("   \r\n\t\r\n".stripIndent(), "\n\n", "optOut all blank");

        // outdent across non-blank lines + last line when blank.
        checkEq("    a\n      b\n  ".stripIndent(), "  a\n    b\n", "last blank sets smaller outdent");
        checkEq("    a\n      b\n    ".stripIndent(), "a\n  b\n", "last blank matches outdent");
        checkEq("    a\n      b\n        ".stripIndent(), "a\n  b\n", "last blank larger than outdent");
        checkEq("    a\n  \n      b".stripIndent(), "a\n\n  b", "middle blank ignored for outdent");
        checkEq("    a\n\n      b".stripIndent(), "a\n\n  b", "middle empty ignored for outdent");
        checkEq("a\n    b\n    ".stripIndent(), "a\n    b\n", "zero outdent from first line");
        checkEq("    a\nb\n    ".stripIndent(), "    a\nb\n", "zero outdent from middle line");
        checkEq("    a\n    b".stripIndent(), "a\nb", "equal indent no trailing blank");
        checkEq("   \n   ".stripIndent(), "\n", "all blank two lines");
        checkEq("   \n\n  ".stripIndent(), "\n\n", "all blank three lines");
        checkEq("  a  \r\n    b\t\r  c  ".stripIndent(), "a\n  b\nc", "mixed CRLF CR and trailing ws");
        checkEq("a\r\rb".stripIndent(), "a\n\nb", "double CR");

        // Tabs count as 1 whitespace char (no tab-stop expansion).
        checkEq("\ta\n  b".stripIndent(), "a\n b", "tab vs spaces");
        checkEq(" \ta\n\t b".stripIndent(), "a\nb", "space-tab vs tab-space");

        // Unicode whitespace vs NBSP exclusions (U+00A0, U+2007, U+202F).
        checkEq("\u00A0a\n  b".stripIndent(), "\u00A0a\n  b", "NBSP not whitespace leading");
        checkEq("\u2007a\n  b".stripIndent(), "\u2007a\n  b", "figure space not whitespace");
        checkEq("\u202Fa\n  b".stripIndent(), "\u202Fa\n  b", "narrow NBSP not whitespace");
        checkEq("  a\u00A0  \n  b".stripIndent(), "a\u00A0\nb", "NBSP kept at end after stripping spaces");
        checkEq("  a\u2007 \n  b".stripIndent(), "a\u2007\nb", "figure space kept at end");
        checkEq("  a\u202F \n  b".stripIndent(), "a\u202F\nb", "narrow NBSP kept at end");
        checkEq("\u1680\u2000a\u200A\n  b\u205F\u3000".stripIndent(), "a\nb", "unicode space separators");
        checkEq("\u2028a\u2029\n b".stripIndent(), "a\nb", "line/para separators are whitespace not newlines");
        checkEq("\u000B\fa\u001C\u001D\n  b\u001E\u001F".stripIndent(), "a\nb", "ASCII control whitespace");

        // Embedded NUL, surrogate pairs, unchanged multi-line fast path, and long string (>256).
        checkEq("  \uD83D\uDE00\u0000  \n  x".stripIndent(), "\uD83D\uDE00\u0000\nx", "surrogates and nul");
        checkEq("line1\nline2".stripIndent(), "line1\nline2", "unchanged multiline");
        StringBuilder sb = new StringBuilder();
        StringBuilder exp = new StringBuilder();
        for (int i = 0; i < 60; i++) {
            sb.append("    row").append(i).append("  \r\n");
            exp.append("  row").append(i).append('\n');
        }
        sb.append("  ");
        checkEq(sb.toString().stripIndent(), exp.toString(), "long multiline heap buffer");

        // Text-block pipeline: stripIndent() then translateEscapes().
        String rawBlock = "    hello\\s  \n      world\\n  \n    ";
        checkEq(rawBlock.stripIndent().translateEscapes(), "hello \n  world\n\n", "stripIndent then translateEscapes");
    }

    public static void main(String[] args) {
        testTranslateEscapes();
        testStripIndent();
        testIntStreamIterate();
        testLongStreamIterate();
        System.out.println("FR48_JDK15_STREAM_OK");
    }
}
