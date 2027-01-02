import java.text.DateFormat;
import java.text.DecimalFormatSymbols;
import java.text.MessageFormat;
import java.text.NumberFormat;
import java.text.SimpleDateFormat;
import java.time.Duration;
import java.time.temporal.ChronoUnit;
import java.time.temporal.Temporal;
import java.time.temporal.TemporalUnit;
import java.time.temporal.UnsupportedTemporalTypeException;
import java.util.Calendar;
import java.util.Collections;
import java.util.Date;
import java.util.Enumeration;
import java.util.HashSet;
import java.util.Hashtable;
import java.util.ListResourceBundle;
import java.util.Locale;
import java.util.ResourceBundle;
import java.util.Set;
import java.util.TimeZone;
import java.util.function.Function;

// Regression tests for Duration.of/plus/minus(long, TemporalUnit) and CLDR/LocaleProviderAdapter
// formatting (NumberFormat, DecimalFormatSymbols, MessageFormat, DateFormat, Calendar).
public final class Fr53DurationLocaleTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static final class CustomUnit implements TemporalUnit {
        private final Duration dur;
        private final boolean estimated;
        int getDurationCalls;

        CustomUnit(Duration dur, boolean estimated) {
            this.dur = dur;
            this.estimated = estimated;
        }

        @Override
        public Duration getDuration() {
            getDurationCalls++;
            return dur;
        }

        @Override
        public boolean isDurationEstimated() {
            return estimated;
        }

        @Override
        public boolean isDateBased() {
            return false;
        }

        @Override
        public boolean isTimeBased() {
            return true;
        }

        @Override
        @SuppressWarnings("unchecked")
        public <R extends Temporal> R addTo(R temporal, long amount) {
            throw new UnsupportedOperationException();
        }

        @Override
        public long between(Temporal t1, Temporal t2) {
            throw new UnsupportedOperationException();
        }

        @Override
        public String toString() {
            return estimated ? "CustomEstimated" : "CustomExact";
        }
    }

    private static void testDurationTemporalUnit() {
        // Null unit -> NPE (even when amount == 0)
        for (long amt : new long[] {0L, 5L}) {
            boolean threw = false;
            try {
                Duration.of(amt, null);
            } catch (NullPointerException e) {
                threw = true;
            }
            check(threw, "Duration.of(" + amt + ", null) NPE");
        }

        // All exact ChronoUnits (positive, negative, zero)
        check(Duration.of(0L, ChronoUnit.NANOS).equals(Duration.ZERO), "0 nanos");
        check(Duration.of(0L, ChronoUnit.DAYS).equals(Duration.ZERO), "0 days");
        check(Duration.of(1_500_000_000L, ChronoUnit.NANOS).equals(Duration.ofSeconds(1, 500_000_000)), "nanos");
        check(Duration.of(-1L, ChronoUnit.NANOS).equals(Duration.ofSeconds(-1, 999_999_999)), "neg nanos");
        check(Duration.of(2_500_000L, ChronoUnit.MICROS).equals(Duration.ofSeconds(2, 500_000_000)), "micros");
        check(Duration.of(-1L, ChronoUnit.MICROS).equals(Duration.ofSeconds(-1, 999_999_000)), "neg micros");
        check(Duration.of(1234L, ChronoUnit.MILLIS).equals(Duration.ofMillis(1234L)), "millis");
        check(Duration.of(-1500L, ChronoUnit.MILLIS).equals(Duration.ofSeconds(-2, 500_000_000)), "neg millis");
        check(Duration.of(42L, ChronoUnit.SECONDS).equals(Duration.ofSeconds(42L)), "seconds");
        check(Duration.of(3L, ChronoUnit.MINUTES).equals(Duration.ofMinutes(3L)), "minutes");
        check(Duration.of(-2L, ChronoUnit.HOURS).equals(Duration.ofHours(-2L)), "hours");
        check(Duration.of(3L, ChronoUnit.HALF_DAYS).equals(Duration.ofHours(36L)), "half days");
        check(Duration.of(-1L, ChronoUnit.HALF_DAYS).equals(Duration.ofSeconds(-43200L)), "neg half day");
        check(Duration.of(2L, ChronoUnit.DAYS).equals(Duration.ofDays(2L)), "days");
        check(Duration.of(-3L, ChronoUnit.DAYS).equals(Duration.ofDays(-3L)), "neg days");

        // Boundary non-overflow values on sub-second units
        Duration minNanos = Duration.of(Long.MIN_VALUE, ChronoUnit.NANOS);
        check(minNanos.getSeconds() == -9223372037L && minNanos.getNano() == 145224192, "MIN_VALUE nanos");
        Duration minMicros = Duration.of(Long.MIN_VALUE, ChronoUnit.MICROS);
        check(minMicros.getSeconds() == -9223372036855L && minMicros.getNano() == 224192000, "MIN_VALUE micros");
        Duration maxMicros = Duration.of(Long.MAX_VALUE, ChronoUnit.MICROS);
        check(maxMicros.getSeconds() == 9223372036854L && maxMicros.getNano() == 775807000, "MAX_VALUE micros");
        Duration minMillis = Duration.of(Long.MIN_VALUE, ChronoUnit.MILLIS);
        check(minMillis.getSeconds() == -9223372036854776L && minMillis.getNano() == 192000000, "MIN_VALUE millis");
        Duration minSecs = Duration.of(Long.MIN_VALUE, ChronoUnit.SECONDS);
        check(minSecs.getSeconds() == Long.MIN_VALUE && minSecs.getNano() == 0, "MIN_VALUE seconds");

        // Overflow -> ArithmeticException
        ChronoUnit[] overflowUnits = new ChronoUnit[] {
            ChronoUnit.MINUTES, ChronoUnit.HOURS, ChronoUnit.HALF_DAYS, ChronoUnit.DAYS
        };
        for (ChronoUnit u : overflowUnits) {
            for (long extreme : new long[] {Long.MAX_VALUE, Long.MIN_VALUE}) {
                boolean threw = false;
                try {
                    Duration.of(extreme, u);
                } catch (ArithmeticException e) {
                    threw = true;
                }
                check(threw, "overflow " + u + " " + extreme);
            }
        }
        boolean dayOv = false;
        try {
            Duration.of(Long.MAX_VALUE / 86400L + 1L, ChronoUnit.DAYS);
        } catch (ArithmeticException e) {
            dayOv = true;
        }
        check(dayOv, "DAYS boundary overflow");

        // Estimated ChronoUnits -> UnsupportedTemporalTypeException (even for amount == 0)
        ChronoUnit[] estimated = new ChronoUnit[] {
            ChronoUnit.WEEKS, ChronoUnit.MONTHS, ChronoUnit.YEARS, ChronoUnit.DECADES,
            ChronoUnit.CENTURIES, ChronoUnit.MILLENNIA, ChronoUnit.ERAS, ChronoUnit.FOREVER
        };
        for (ChronoUnit u : estimated) {
            for (long amt : new long[] {0L, 1L}) {
                boolean threw = false;
                try {
                    Duration.of(amt, u);
                } catch (UnsupportedTemporalTypeException e) {
                    threw = true;
                }
                check(threw, "estimated " + u + " amt=" + amt);
            }
        }

        // Custom TemporalUnit: exact and estimated
        CustomUnit exactUnit = new CustomUnit(Duration.ofSeconds(1L, 500_000_000L), false);
        check(Duration.of(0L, exactUnit).equals(Duration.ZERO), "custom zero");
        check(exactUnit.getDurationCalls == 0, "custom zero skips getDuration");
        check(Duration.of(3L, exactUnit).equals(Duration.ofSeconds(4L, 500_000_000L)), "custom pos");
        check(Duration.of(-3L, exactUnit).equals(Duration.ofSeconds(-5L, 500_000_000L)), "custom neg");
        boolean custOv = false;
        try {
            Duration.of(Long.MAX_VALUE, exactUnit);
        } catch (ArithmeticException e) {
            custOv = true;
        }
        check(custOv, "custom overflow");

        CustomUnit estUnit = new CustomUnit(Duration.ofSeconds(10L), true);
        boolean custEst = false;
        try {
            Duration.of(0L, estUnit);
        } catch (UnsupportedTemporalTypeException e) {
            custEst = true;
        }
        check(custEst, "custom estimated throws even on 0");

        // Duration.plus / minus(long, TemporalUnit) & multipliedBy
        Duration base = Duration.ofSeconds(10L, 250_000_000L);
        check(base.plus(500L, ChronoUnit.MILLIS).equals(Duration.ofSeconds(10L, 750_000_000L)), "plus millis");
        check(base.plus(2L, ChronoUnit.MICROS).equals(Duration.ofSeconds(10L, 250_002_000L)), "plus micros");
        check(base.minus(1L, ChronoUnit.SECONDS).equals(Duration.ofSeconds(9L, 250_000_000L)), "minus seconds");
        check(Duration.ZERO.minus(Long.MIN_VALUE, ChronoUnit.NANOS).equals(
                Duration.ofSeconds(9223372036L, 854775808L)), "minus MIN_VALUE nanos");
        boolean minusOv = false;
        try {
            Duration.ZERO.minus(Long.MIN_VALUE, ChronoUnit.SECONDS);
        } catch (ArithmeticException e) {
            minusOv = true;
        }
        check(minusOv, "minus MIN_VALUE seconds overflow");
        check(Duration.ofSeconds(-2L, 500_000_000L).multipliedBy(-2L).equals(Duration.ofSeconds(3L)), "neg multipliedBy");

        // CanonicalDuration-style lambda usage
        ChronoUnit[] canon = new ChronoUnit[] {
            ChronoUnit.DAYS, ChronoUnit.HOURS, ChronoUnit.MINUTES,
            ChronoUnit.SECONDS, ChronoUnit.MILLIS, ChronoUnit.NANOS
        };
        for (ChronoUnit u : canon) {
            Function<Number, Duration> fn = (Number n) -> Duration.of(n.longValue(), u);
            check(fn.apply(Long.valueOf(1L)).isPositive(), "lambda positive " + u);
        }
    }

    private static final class ParentBundle extends ListResourceBundle {
        @Override
        protected Object[][] getContents() {
            return new Object[][] {
                {"onlyParent", "fromParent"},
                {"shared", "parentVal"},
                {"arr", new String[] {"a", "b"}},
            };
        }
    }

    private static final class ChildBundle extends ListResourceBundle {
        ChildBundle(ResourceBundle parent) {
            setParent(parent);
        }

        @Override
        protected Object[][] getContents() {
            return new Object[][] {
                {"onlyChild", "fromChild"},
                {"shared", "childVal"},
            };
        }

        @Override
        protected Set<String> handleKeySet() {
            return super.handleKeySet();
        }
    }

    private static void testLocaleAndCldr() {
        // NumberFormat & DecimalFormatSymbols (exercises LocaleProviderAdapter -> CLDR -> Bundles -> FormatData)
        NumberFormat intUs = NumberFormat.getIntegerInstance(Locale.US);
        check("123,456".equals(intUs.format(123456L)), "NumberFormat integer US: " + intUs.format(123456L));
        NumberFormat numUs = NumberFormat.getNumberInstance(Locale.US);
        check("1,234.5".equals(numUs.format(1234.5)), "NumberFormat number US: " + numUs.format(1234.5));
        NumberFormat pctUs = NumberFormat.getPercentInstance(Locale.US);
        check("42%".equals(pctUs.format(0.42)), "NumberFormat percent US: " + pctUs.format(0.42));
        NumberFormat curUs = NumberFormat.getCurrencyInstance(Locale.US);
        String curStr = curUs.format(12.34);
        check(curStr != null && curStr.contains("12.34"), "NumberFormat currency US: " + curStr);

        // ROOT and non-English locales must not throw ServiceConfigurationError
        String rootFmt = NumberFormat.getIntegerInstance(Locale.ROOT).format(123456L);
        check(rootFmt != null && rootFmt.contains("123"), "NumberFormat ROOT: " + rootFmt);
        String frFmt = NumberFormat.getIntegerInstance(Locale.forLanguageTag("fr-FR")).format(123456L);
        check(frFmt != null && frFmt.contains("123"), "NumberFormat fr-FR: " + frFmt);

        DecimalFormatSymbols dfs = DecimalFormatSymbols.getInstance(Locale.US);
        check(dfs.getDecimalSeparator() == '.', "DFS decimal sep");
        check(dfs.getGroupingSeparator() == ',', "DFS grouping sep");
        check(dfs.getZeroDigit() == '0', "DFS zero digit");

        // MessageFormat static (javac JavacMessages formatting path)
        check("items=42".equals(MessageFormat.format("items={0}", Integer.valueOf(42))), "MessageFormat static");

        // SimpleDateFormat, DateFormat, Calendar (exercises FormatData + CalendarData)
        SimpleDateFormat sdf = new SimpleDateFormat("EEE MMM dd yyyy HH:mm", Locale.US);
        sdf.setTimeZone(TimeZone.getTimeZone("UTC"));
        String ds = sdf.format(new Date(0L));
        check("Thu Jan 01 1970 00:00".equals(ds), "SimpleDateFormat US: " + ds);

        DateFormat df = DateFormat.getDateInstance(DateFormat.SHORT, Locale.US);
        df.setTimeZone(TimeZone.getTimeZone("UTC"));
        String shortDs = df.format(new Date(0L));
        check(shortDs != null && shortDs.contains("70"), "DateFormat SHORT US: " + shortDs);

        Calendar cal = Calendar.getInstance(TimeZone.getTimeZone("UTC"), Locale.US);
        cal.setTimeInMillis(0L);
        check(cal.get(Calendar.YEAR) == 1970, "Calendar year 1970");
        check(cal.getFirstDayOfWeek() == Calendar.SUNDAY, "Calendar US first day Sunday");

        // Locale equality, hashCode, script/variant, language tags
        Locale l1 = Locale.forLanguageTag("en-US");
        check(l1.equals(Locale.US) && l1.hashCode() == Locale.US.hashCode(), "Locale.US equals/hashCode");
        check("en-US".equals(Locale.US.toLanguageTag()), "Locale.US toLanguageTag");
        check("und".equals(Locale.ROOT.toLanguageTag()), "Locale.ROOT toLanguageTag");
        Locale posix = Locale.forLanguageTag("en-US-POSIX");
        check("en".equals(posix.getLanguage()) && "US".equals(posix.getCountry()) &&
              "POSIX".equals(posix.getVariant()), "Locale en-US-POSIX");
        check(Locale.US.stripExtensions().equals(Locale.US), "stripExtensions");

        // ResourceBundle parent chain, getStringArray, getKeys() Enumeration, super.handleKeySet()
        ChildBundle cb = new ChildBundle(new ParentBundle());
        check("fromChild".equals(cb.getString("onlyChild")), "rb child key");
        check("fromParent".equals(cb.getString("onlyParent")), "rb parent key");
        check("childVal".equals(cb.getString("shared")), "rb child overrides parent");
        String[] arr = cb.getStringArray("arr");
        check(arr.length == 2 && "a".equals(arr[0]) && "b".equals(arr[1]), "rb getStringArray");
        check(cb.containsKey("onlyParent") && cb.containsKey("onlyChild") && !cb.containsKey("missing"), "rb containsKey");
        Set<String> fromEnum = new HashSet<>();
        Enumeration<String> en = cb.getKeys();
        check(((Object) en) instanceof Enumeration<?>, "rb getKeys instanceof Enumeration");
        while (en.hasMoreElements()) fromEnum.add(en.nextElement());
        check(fromEnum.equals(cb.keySet()) && fromEnum.size() == 4, "rb getKeys Enumeration");
        Enumeration<String> emptyEn = Collections.emptyEnumeration();
        check(((Object) emptyEn) instanceof Enumeration<?> && !emptyEn.hasMoreElements(), "emptyEnumeration");
        Hashtable<String, String> ht = new Hashtable<>();
        ht.put("k", "v");
        Enumeration<String> htKeys = ht.keys();
        check(((Object) htKeys) instanceof Enumeration<?> && htKeys.hasMoreElements() && "k".equals(htKeys.nextElement()),
              "Hashtable.keys Enumeration");

        // Class.forName(Module, String): null on missing/array/slash, NPE on null args
        Module mod = String.class.getModule();
        check(Class.forName(mod, "java.lang.String") == String.class, "forName(Module, String) hit");
        check(Class.forName(mod, "no.such.MissingClass") == null, "forName(Module, String) miss");
        check(Class.forName(mod, "[Ljava.lang.String;") == null, "forName(Module, String) array");
        check(Class.forName(mod, "java/lang/String") == null, "forName(Module, String) slash");
        boolean modNpe = false;
        try {
            Class.forName((Module) null, "java.lang.String");
        } catch (NullPointerException e) {
            modNpe = true;
        }
        check(modNpe, "forName(null, String) NPE");

        // Locale.of overloads + NPE
        check(Locale.of("en", "US").equals(Locale.US), "Locale.of(en, US)");
        check(Locale.of("en").equals(Locale.ENGLISH), "Locale.of(en)");
        check("POSIX".equals(Locale.of("en", "US", "POSIX").getVariant()), "Locale.of(en, US, POSIX)");
        check("".equals(Locale.of("", "", "POSIX").toString()), "Locale variant-only toString");
        boolean locNpe = false;
        try {
            Locale.of("en", null);
        } catch (NullPointerException e) {
            locNpe = true;
        }
        check(locNpe, "Locale.of(en, null) NPE");

        // Verify GC keeps cached ResourceBundle metadata / parent chains alive
        System.gc();
        check("fromParent".equals(cb.getString("onlyParent")), "post-GC rb parent");
        check("9,876".equals(NumberFormat.getIntegerInstance(Locale.US).format(9876L)), "post-GC NumberFormat");
    }

    public static void main(String[] args) {
        testDurationTemporalUnit();
        testLocaleAndCldr();
        System.out.println("FR53_DURATION_LOCALE_OK");
    }
}
