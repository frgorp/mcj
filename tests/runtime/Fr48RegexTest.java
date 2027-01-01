import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.regex.MatchResult;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.regex.PatternSyntaxException;

public class Fr48RegexTest {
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
            throw new AssertionError("FAIL: " + msg + " wrong exception " + t, t);
        }
        throw new AssertionError("FAIL: " + msg + " expected " + exType.getName());
    }

    // Mirrors Guava Splitter.onPattern(pat).splitToList(input) using Matcher.find(int)/start/end.
    private static List<String> splitterLike(Pattern p, String input, boolean omitEmpty) {
        List<String> out = new ArrayList<>();
        Matcher m = p.matcher(input);
        int offset = 0;
        int nextStart = 0;
        while (offset != -1) {
            int sepStart = m.find(offset) ? m.start() : -1;
            int end;
            if (sepStart == -1) {
                end = input.length();
                offset = -1;
            } else {
                end = sepStart;
                offset = m.end();
            }
            if (offset == nextStart) {
                offset++;
                if (offset > input.length()) offset = -1;
                continue;
            }
            String part = input.substring(nextStart, end);
            nextStart = offset;
            if (!omitEmpty || !part.isEmpty()) out.add(part);
        }
        return out;
    }

    private static List<String> findAllSpans(Pattern p, String input) {
        List<String> out = new ArrayList<>();
        Matcher m = p.matcher(input);
        while (m.find()) {
            out.add(m.start() + ":" + m.end() + ":" + m.group());
        }
        return out;
    }

    private static void testNamingConventions() {
        Pattern nc = Pattern.compile("_|(?<=[a-z0-9])(?=[A-Z])|(?<![0-9_])(?=[0-9]+$)");
        // Guava Splitter.onPattern checks !pattern.matcher("").matches().
        check(!nc.matcher("").matches(), "nc must not match empty");
        checkEq(nc.matcher("_").matches(), true, "nc matches underscore");
        checkEq(nc.matcher("").lookingAt(), false, "nc lookingAt empty");

        checkEq(splitterLike(nc, "fooBar", true), Arrays.asList("foo", "Bar"), "split fooBar");
        checkEq(splitterLike(nc, "FOO_BAR", true), Arrays.asList("FOO", "BAR"), "split FOO_BAR");
        checkEq(splitterLike(nc, "foo2Bar", true), Arrays.asList("foo2", "Bar"), "split foo2Bar");
        checkEq(splitterLike(nc, "foo2", true), Arrays.asList("foo", "2"), "split foo2");
        checkEq(splitterLike(nc, "foo_2", true), Arrays.asList("foo", "2"), "split foo_2");
        checkEq(splitterLike(nc, "foo123", true), Arrays.asList("foo", "123"), "split foo123");
        checkEq(splitterLike(nc, "", true), Arrays.asList(), "split empty omit");
        checkEq(splitterLike(nc, "_", true), Arrays.asList(), "split underscore omit");
        checkEq(splitterLike(nc, "aBCd", true), Arrays.asList("a", "BCd"), "split aBCd");
        checkEq(splitterLike(nc, "http2URL", true), Arrays.asList("http2", "URL"), "split http2URL");
        checkEq(splitterLike(nc, "foo__bar", true), Arrays.asList("foo", "bar"), "split foo__bar omit");
        checkEq(splitterLike(nc, "foo__bar", false), Arrays.asList("foo", "", "bar"), "split foo__bar keep");
        checkEq(splitterLike(nc, "2", true), Arrays.asList("2"), "split single digit");

        // Pattern.split & limit
        checkEq(Arrays.asList(nc.split("fooBar")), Arrays.asList("foo", "Bar"), "Pattern.split fooBar");
        checkEq(Arrays.asList(nc.split("FOO_BAR")), Arrays.asList("FOO", "BAR"), "Pattern.split FOO_BAR");
        checkEq(Arrays.asList(nc.split("foo2Bar")), Arrays.asList("foo2", "Bar"), "Pattern.split foo2Bar");
        checkEq(Arrays.asList(nc.split("foo2")), Arrays.asList("foo", "2"), "Pattern.split foo2");
        checkEq(Arrays.asList(nc.split("foo_2")), Arrays.asList("foo", "2"), "Pattern.split foo_2");
        checkEq(Arrays.asList(nc.split("foo123")), Arrays.asList("foo", "123"), "Pattern.split foo123");
        checkEq(Arrays.asList(nc.split("")), Arrays.asList(""), "Pattern.split empty");
        checkEq(Arrays.asList(nc.split("_")), Arrays.asList(), "Pattern.split underscore");
        checkEq(Arrays.asList(nc.split("2")), Arrays.asList("2"), "Pattern.split digit");
        checkEq(Arrays.asList(nc.split("foo__bar")), Arrays.asList("foo", "", "bar"), "Pattern.split foo__bar");
        checkEq(Arrays.asList(nc.split("foo_bar_", -1)), Arrays.asList("foo", "bar", ""), "Pattern.split -1");
        checkEq(Arrays.asList(nc.split("foo_bar_", 2)), Arrays.asList("foo", "bar_"), "Pattern.split 2");
        checkEq(Arrays.asList(nc.split("foo_bar_", 1)), Arrays.asList("foo_bar_"), "Pattern.split 1");

        // Matcher.find() must not duplicate zero-width matches.
        checkEq(findAllSpans(nc, "fooBar"), Arrays.asList("3:3:"), "findAll fooBar");
        checkEq(findAllSpans(nc, "foo_2"), Arrays.asList("3:4:_"), "findAll foo_2");
        checkEq(findAllSpans(nc, "foo123"), Arrays.asList("3:3:"), "findAll foo123");
        checkEq(findAllSpans(nc, "http2URL"), Arrays.asList("5:5:"), "findAll http2URL");
        checkEq(findAllSpans(nc, "aBCd99"), Arrays.asList("1:1:", "4:4:"), "findAll aBCd99");
        checkEq(findAllSpans(nc, "2"), Arrays.asList("0:0:"), "findAll 2");

        // replaceAll / replaceFirst
        checkEq(nc.matcher("fooBar").replaceAll("-"), "foo-Bar", "replaceAll fooBar");
        checkEq(nc.matcher("foo2").replaceAll("-"), "foo-2", "replaceAll foo2");
        checkEq(nc.matcher("foo_2").replaceAll("-"), "foo-2", "replaceAll foo_2");
        checkEq(nc.matcher("http2URL").replaceAll("-"), "http2-URL", "replaceAll http2URL");
        checkEq(nc.matcher("aBCd99").replaceFirst("-"), "a-BCd99", "replaceFirst aBCd99");
        checkEq(nc.matcher("2").replaceAll("-"), "-2", "replaceAll 2");

        // Zero-width std::regex lookahead (no lookbehind) also must not duplicate.
        checkEq(findAllSpans(Pattern.compile("(?=[A-Z])"), "fooBarBaz"),
                Arrays.asList("3:3:", "6:6:"), "std::regex lookahead no dup");
    }

    private static void testLookbehindAndLookahead() {
        // Positive and negative fixed-length lookbehind.
        checkEq(findAllSpans(Pattern.compile("(?<=foo)bar"), "foobar bazbar foo"),
                Arrays.asList("3:6:bar"), "pos lb fixed");
        checkEq(findAllSpans(Pattern.compile("(?<!foo)bar"), "foobar bazbar bar"),
                Arrays.asList("10:13:bar", "14:17:bar"), "neg lb start-of-string");
        checkEq(Pattern.compile("(?<=a)b").matcher("b").find(), false, "pos lb at pos 0");
        checkEq(Pattern.compile("(?<!a)b").matcher("b").find(), true, "neg lb at pos 0");
        checkEq(Pattern.compile("(?<!a)b").matcher("b").lookingAt(), true, "neg lb lookingAt pos 0");

        // Variable bounded-length lookbehind (alternation, optional, {m,n}).
        Pattern vlb = Pattern.compile("(?<=a|bc)X");
        checkEq(findAllSpans(vlb, "X aX bX bcX"), Arrays.asList("3:4:X", "10:11:X"), "alt lb");
        Pattern qlb = Pattern.compile("(?<=\\d{1,3}):");
        checkEq(findAllSpans(qlb, ": 1: 123: 1234:"), Arrays.asList("3:4::", "8:9::", "14:15::"), "quant lb");
        Pattern nqlb = Pattern.compile("(?<!ab?)X");
        checkEq(findAllSpans(nqlb, "X aX abX cX"), Arrays.asList("0:1:X", "10:11:X"), "neg opt lb");

        // Lookbehind + capturing groups + named groups + replacement backrefs + toMatchResult.
        Pattern cap = Pattern.compile("(?<=(?<tag>[a-z]{3})=)(\\w+)");
        Matcher m = cap.matcher("k1=v1 foo=bar =nope");
        checkEq(m.groupCount(), 2, "groupCount");
        check(m.find(), "cap find 1");
        checkEq(m.group(0), "bar", "cap g0");
        checkEq(m.group(1), "foo", "cap g1 (inside lb)");
        checkEq(m.group("tag"), "foo", "cap named tag");
        checkEq(m.group(2), "bar", "cap g2");
        MatchResult mr = m.toMatchResult();
        check(!m.find(), "cap no find 2");
        checkEq(mr.group(2), "bar", "snapshot group 2");
        checkEq(cap.matcher("foo=1 bar=2").replaceAll("[$1:$2]"), "foo=[foo:1] bar=[bar:2]", "replaceAll with group");

        // Negative lookbehind rejects when inner matches and succeeds with null group otherwise.
        Pattern ncap = Pattern.compile("(?<!(x))y");
        check(!ncap.matcher("xy").find(), "ncap rejects xy");
        Matcher nm = ncap.matcher("ay");
        check(nm.find() && nm.start() == 1 && nm.group(1) == null, "ncap ay");

        // Negative and positive lookahead combined with lookbehind.
        Pattern both = Pattern.compile("(?<=\\w)(?!\\d)(?=[A-Z])");
        checkEq(both.matcher("fooBar").replaceAll("_"), "foo_Bar", "lb + neg la + pos la");

        // Flags: CASE_INSENSITIVE, MULTILINE, DOTALL, inline scoped flags, \A/\Z/\z/\b.
        Pattern ci = Pattern.compile("(?<=foo)bar", Pattern.CASE_INSENSITIVE);
        checkEq(findAllSpans(ci, "FOOBAR FooBar xbar"), Arrays.asList("3:6:BAR", "10:13:Bar"), "icase lb");
        Pattern inlineCi = Pattern.compile("(?i:(?<=[a-z]))9");
        checkEq(findAllSpans(inlineCi, "A9 a9 09"), Arrays.asList("1:2:9", "4:5:9"), "scoped icase lb");
        Pattern ml = Pattern.compile("^\\w+(?<=\\d)$", Pattern.MULTILINE);
        checkEq(findAllSpans(ml, "a1\nbb\nc2\n"), Arrays.asList("0:2:a1", "6:8:c2"), "multiline lb");
        Pattern da = Pattern.compile("(?<=a).(?<=\\n)", Pattern.DOTALL);
        checkEq(da.matcher("a\nb").find(), true, "dotall lb");
        Pattern noda = Pattern.compile("(?<=a).(?<=\\n)");
        checkEq(noda.matcher("a\nb").find(), false, "no dotall lb");
        Pattern az = Pattern.compile("\\A(?<!x)a\\z", Pattern.MULTILINE);
        checkEq(az.matcher("a").find(), true, "\\A\\z match");
        checkEq(az.matcher("a\n").find(), false, "\\z rejects trailing nl");
        Pattern wb = Pattern.compile("(?<=\\b)foo(?=\\b)");
        checkEq(findAllSpans(wb, "foo foobar _foo foo!"), Arrays.asList("0:3:foo", "16:19:foo"), "word boundary lb");

        // Atomic group (?>...) & possessive quantifiers inside custom engine.
        Pattern atom = Pattern.compile("(?<!z)(?>a+)ab");
        checkEq(atom.matcher("aaab").matches(), false, "atomic no backtrack");
        Pattern poss = Pattern.compile("(?<!z)a++ab");
        checkEq(poss.matcher("aaab").matches(), false, "possessive no backtrack");
        Pattern lazy = Pattern.compile("(?<=<).*?(?=>)");
        checkEq(findAllSpans(lazy, "<a><b>"), Arrays.asList("1:2:a", "4:5:b"), "lazy with lb/la");

        // Backreference inside custom engine.
        Pattern br = Pattern.compile("(?<=:)([a-z]+)=\\1");
        checkEq(br.matcher(":ab=ab").find(), true, "backref match");
        checkEq(br.matcher(":ab=cd").find(), false, "backref mismatch");

        // usePattern switching between custom and std::regex.
        Matcher sw = Pattern.compile("(?<=a)b").matcher("ab cd");
        check(sw.find() && sw.start() == 1, "sw custom");
        sw.usePattern(Pattern.compile("cd"));
        check(sw.find() && sw.start() == 3, "sw std::regex");
        sw.usePattern(Pattern.compile("(?<=c)d"));
        check(sw.find(0) && sw.start() == 4, "sw back to custom");

        // Variable/unbounded lookbehind supported in JDK 23 (+, *, {m,}); backref in lb rejected.
        checkEq(Pattern.compile("(?<=a+)b").matcher("aaab").find(), true, "unbounded lb +");
        checkEq(Pattern.compile("(?<=a+)b").matcher("xb").find(), false, "unbounded lb + miss");
        checkEq(Pattern.compile("(?<!a*)b").matcher("aaab").find(), false, "unbounded neg lb *");
        checkEq(Pattern.compile("(?<=a{1,})b").matcher("ab").find(), true, "unbounded lb {1,}");
        checkEq(Pattern.compile("(?<=.*x)y").matcher("abcxy").find(), true, "unbounded lb .*");
        checkThrows(PatternSyntaxException.class, () -> Pattern.compile("(?<=(a)\\1)b"), "backref in lb");
        checkThrows(PatternSyntaxException.class, () -> Pattern.compile("(?<=unclosed"), "unclosed lb");
        checkThrows(PatternSyntaxException.class, () -> Pattern.compile("(?<=a)[unclosed"), "unclosed class");
        checkThrows(PatternSyntaxException.class, () -> Pattern.compile("(?<=a)x{3,1}"), "bad quant range");
        checkThrows(PatternSyntaxException.class, () -> Pattern.compile("(?<=a)b)"), "extra rparen");
        checkThrows(PatternSyntaxException.class, () -> Pattern.compile("[unclosed"), "std unclosed");
        // Stacked quantifiers and quantified bare inline-flag directives must be rejected.
        for (String bad : new String[] {
            "(?<=a)x**", "(?<=a)x+*", "(?<=a)x?*", "(?<=a)x+++", "(?<=a)x??+", "(?<=a)x+*+",
            "(?<=a)x{2}*", "(?i)*", "(?<=a)(?i)*", "(?<=a)x{1000005,1000002}", "(?<=a)x{9999999999}"
        }) {
            checkThrows(PatternSyntaxException.class, () -> Pattern.compile(bad), "bad quant: " + bad);
        }
        // Empty groups and wrapped inline-flag directives remain quantifiable.
        check(Pattern.compile("(?<=^)()*$").matcher("").matches(), "empty cap quant");
        check(Pattern.compile("(?<=^)(?:)*$").matcher("").matches(), "empty nc quant");
        check(Pattern.compile("(?<=^)(?i:)*$").matcher("").matches(), "empty flag-group quant");
        check(Pattern.compile("(?<=^)(?:(?i))*$").matcher("").matches(), "wrapped flag-dir quant");
        check(Pattern.compile("(?<=^)(?:){100000}$").matcher("").matches(), "large empty quant");

        // Long inputs / sequences / non-capturing single-atom quantifiers must stay iterative.
        String a50k = "a".repeat(50000);
        check(Pattern.compile("(?<=^)(?:a)+$").matcher(a50k).matches(), "50k nc single atom");
        check(Pattern.compile("(?<=^)(?i:a)+$").matcher("A".repeat(50000)).matches(), "50k nc icase atom");
        String a100k = "a".repeat(100000);
        check(Pattern.compile("(?<=^)" + a100k).matcher(a100k).matches(), "100k literal seq");

        // Non-multiline $ matches before trailing LF, CR, and CRLF.
        check(Pattern.compile("(?<=^)a$").matcher("a\n").find(), "$ before LF");
        check(Pattern.compile("(?<=^)a$").matcher("a\r\n").find(), "$ before CRLF");
        check(Pattern.compile("(?<=^)a$").matcher("a\r").find(), "$ before CR");

        // appendReplacement throws ISE before NPE on null replacement.
        checkThrows(IllegalStateException.class,
                () -> Pattern.compile("(?<=a)b").matcher("zz").appendReplacement(new StringBuilder(), null),
                "appendReplacement ISE before NPE");
    }

    private static void testErrorProneSpecialPatterns() {
        // Real special-construct patterns from ErrorProne / NullAway / javac.
        check(Pattern.compile(".*(?i:fail).*").matcher("testFAILCase").matches(), "MissingFail");
        Pattern npc = Pattern.compile("\\s*(\\p{javaJavaIdentifierStart}\\p{javaJavaIdentifierPart}*)(\\Q...\\E)?\\s*=\\s*");
        Matcher nm = npc.matcher("  foo... = ");
        check(nm.matches() && "foo".equals(nm.group(1)) && "...".equals(nm.group(2)), "NamedParameterComment");
        Pattern flog = Pattern.compile("[^%]*+(?:%%[^%]*+)*+(%[^%a-zA-Z]*[a-zA-Z])");
        Matcher fm = flog.matcher("100%% ok %d!");
        check(fm.find() && "%d".equals(fm.group(1)), "FloggerArgumentToString");
        check(Pattern.compile("^check(?!ElementIndex|PositionIndex).*").matcher("checkState").matches(), "LenientFormat ok");
        check(!Pattern.compile("^check(?!ElementIndex|PositionIndex).*").matcher("checkElementIndex").matches(), "LenientFormat neg");
        check(Pattern.compile("get(?!CachedSize$|SerializedSize$).+").matcher("getValue").matches(), "NearbyCallers ok");
        check(!Pattern.compile("get(?!CachedSize$|SerializedSize$).+").matcher("getCachedSize").matches(), "NearbyCallers neg");
    }

    public static void main(String[] args) {
        testNamingConventions();
        testLookbehindAndLookahead();
        testErrorProneSpecialPatterns();
        System.out.println("FR48_REGEX_OK");
    }
}
