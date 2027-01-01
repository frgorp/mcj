import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.NoSuchElementException;
import java.util.OptionalDouble;
import java.util.PrimitiveIterator;
import java.util.Spliterator;
import java.util.Spliterators;
import java.util.stream.Collectors;
import java.util.stream.DoubleStream;
import java.util.stream.IntStream;
import java.util.stream.LongStream;
import java.util.stream.Stream;
import java.util.stream.StreamSupport;

public class Fr50DoubleStreamTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static void checkEq(Object actual, Object expected, String msg) {
        if (actual == null ? expected != null : !actual.equals(expected)) {
            throw new AssertionError("FAIL: " + msg + " expected=" + expected + " actual=" + actual);
        }
    }

    private static void checkBits(double actual, double expected, String msg) {
        long a = Double.doubleToRawLongBits(actual);
        long e = Double.doubleToRawLongBits(expected);
        if (Double.isNaN(expected)) {
            check(Double.isNaN(actual), msg + " expected NaN, got " + actual);
        } else if (a != e) {
            throw new AssertionError("FAIL: " + msg + " expected=" + expected + " (0x" + Long.toHexString(e) +
                                     ") actual=" + actual + " (0x" + Long.toHexString(a) + ")");
        }
    }

    static final class Item {
        final double cost;
        Item(double cost) { this.cost = cost; }
        double cost() { return cost; }
    }

    private static void testOptionalDouble() {
        OptionalDouble empty = OptionalDouble.empty();
        check(!empty.isPresent() && empty.isEmpty(), "empty flags");
        checkEq(empty.orElse(7.5), 7.5, "empty orElse");
        checkEq(empty.orElseGet(() -> 9.25), 9.25, "empty orElseGet");
        checkEq(empty.toString(), "OptionalDouble.empty", "empty toString");
        checkEq(empty.hashCode(), 0, "empty hashCode");
        checkEq(empty.stream().count(), 0L, "empty stream");
        boolean threw = false;
        try { empty.getAsDouble(); } catch (NoSuchElementException e) { threw = true; }
        check(threw, "empty getAsDouble throws");
        threw = false;
        try { empty.orElseThrow(); } catch (NoSuchElementException e) { threw = true; }
        check(threw, "empty orElseThrow throws");
        threw = false;
        try { empty.orElseThrow(() -> new IllegalStateException("boom")); } catch (IllegalStateException e) { threw = true; }
        check(threw, "empty orElseThrow(Supplier) throws");

        int[] calls = new int[1];
        empty.ifPresent(v -> calls[0] += 10);
        empty.ifPresentOrElse(v -> calls[0] += 10, () -> calls[0] += 1);
        checkEq(calls[0], 1, "empty ifPresentOrElse");

        OptionalDouble d = OptionalDouble.of(1.5);
        check(d.isPresent() && !d.isEmpty(), "present flags");
        checkEq(d.getAsDouble(), 1.5, "getAsDouble");
        checkEq(d.orElse(9.0), 1.5, "present orElse");
        checkEq(d.orElseGet(() -> 9.0), 1.5, "present orElseGet");
        checkEq(d.toString(), "OptionalDouble[1.5]", "present toString");
        checkEq(d.hashCode(), Double.hashCode(1.5), "present hashCode");
        check(d.equals(OptionalDouble.of(1.5)) && !d.equals(empty), "equals");
        check(OptionalDouble.of(Double.NaN).equals(OptionalDouble.of(Double.NaN)), "NaN equals");
        check(!OptionalDouble.of(0.0).equals(OptionalDouble.of(-0.0)), "+0.0 != -0.0");
        checkEq(OptionalDouble.of(Double.NaN).toString(), "OptionalDouble[NaN]", "NaN toString");
        checkEq(OptionalDouble.of(-0.0).toString(), "OptionalDouble[-0.0]", "-0.0 toString");
        checkEq(d.stream().sum(), 1.5, "present stream");
        double[] seen = new double[1];
        d.ifPresent(v -> seen[0] = v);
        checkEq(seen[0], 1.5, "ifPresent");
        d.ifPresentOrElse(v -> seen[0] = v + 1.0, () -> calls[0] += 100);
        checkEq(seen[0], 2.5, "ifPresentOrElse");
        checkEq(calls[0], 1, "present empty action not called");
    }

    private static void testMapToDoubleAndCoreOps() {
        List<Item> items = Arrays.asList(new Item(1.25), new Item(2.5), new Item(0.75));
        checkEq(items.stream().mapToDouble(Item::cost).sum(), 4.5, "method ref mapToDouble sum");
        checkEq(items.stream().mapToDouble(it -> it.cost * 2.0).sum(), 9.0, "lambda mapToDouble sum");
        checkEq(Stream.<Item>empty().mapToDouble(Item::cost).sum(), 0.0, "empty mapToDouble sum");

        // Lazy infinite Stream -> mapToDouble -> limit.
        double lazySum = Stream.iterate(1.0, x -> x + 1.0).mapToDouble(x -> x * 0.5).limit(4).sum();
        checkEq(lazySum, 5.0, "lazy Stream.mapToDouble.limit");

        // empty / of / filter / map / skip / limit / takeWhile / dropWhile / peek / count / toArray.
        checkBits(DoubleStream.empty().sum(), 0.0, "empty sum");
        check(!DoubleStream.empty().average().isPresent(), "empty average");
        check(!DoubleStream.empty().min().isPresent(), "empty min");
        check(!DoubleStream.empty().max().isPresent(), "empty max");
        check(!DoubleStream.empty().findFirst().isPresent(), "empty findFirst");
        checkEq(DoubleStream.empty().count(), 0L, "empty count");
        checkEq(DoubleStream.of(3.5).sum(), 3.5, "of(1) sum");

        double[] raw = new double[] {1.0, 2.0, 3.0, 4.0, 5.0, 6.0};
        List<Double> peeked = new ArrayList<>();
        double[] res = DoubleStream.of(raw)
                .filter(x -> x >= 2.0)
                .map(x -> x * 10.0)
                .skip(1)
                .limit(3)
                .peek(peeked::add)
                .toArray();
        check(Arrays.equals(res, new double[] {30.0, 40.0, 50.0}), "pipeline toArray");
        checkEq(peeked, Arrays.asList(30.0, 40.0, 50.0), "peek");

        check(Arrays.equals(DoubleStream.of(1.0, 2.0, 5.0, 1.0).takeWhile(x -> x < 4.0).toArray(),
                            new double[] {1.0, 2.0}), "takeWhile");
        check(Arrays.equals(DoubleStream.of(1.0, 2.0, 5.0, 1.0).dropWhile(x -> x < 4.0).toArray(),
                            new double[] {5.0, 1.0}), "dropWhile");

        // iterate 2-arg, 3-arg, generate.
        check(Arrays.equals(DoubleStream.iterate(0.5, x -> x + 0.5).limit(3).toArray(),
                            new double[] {0.5, 1.0, 1.5}), "iterate 2-arg");
        check(Arrays.equals(DoubleStream.iterate(1.0, x -> x < 8.0, x -> x * 2.0).toArray(),
                            new double[] {1.0, 2.0, 4.0}), "iterate 3-arg");
        double[] gen = new double[] {1.0};
        check(Arrays.equals(DoubleStream.generate(() -> gen[0]++).limit(3).toArray(),
                            new double[] {1.0, 2.0, 3.0}), "generate");

        // boxed / mapToObj / mapToInt / mapToLong / asDoubleStream.
        checkEq(DoubleStream.iterate(1.0, x -> x + 1.0).boxed().limit(3).collect(Collectors.toList()),
                Arrays.asList(1.0, 2.0, 3.0), "lazy boxed");
        checkEq(DoubleStream.of(1.5, 2.5).mapToObj(x -> "v=" + x).collect(Collectors.toList()),
                Arrays.asList("v=1.5", "v=2.5"), "mapToObj");
        check(Arrays.equals(DoubleStream.of(1.9, 2.1).mapToInt(x -> (int) x).toArray(), new int[] {1, 2}), "mapToInt");
        check(Arrays.equals(DoubleStream.of(3.0, 4.0).mapToLong(x -> (long) x).toArray(), new long[] {3L, 4L}), "mapToLong");
        check(Arrays.equals(IntStream.of(1, 2).asDoubleStream().toArray(), new double[] {1.0, 2.0}), "IntStream.asDoubleStream");
        check(Arrays.equals(LongStream.of(3L, 4L).asDoubleStream().toArray(), new double[] {3.0, 4.0}), "LongStream.asDoubleStream");
        checkEq(IntStream.of(2, 4).mapToDouble(i -> i * 0.5).sum(), 3.0, "IntStream.mapToDouble");
        checkEq(LongStream.of(2L, 4L).mapToDouble(l -> l * 0.25).sum(), 1.5, "LongStream.mapToDouble");

        // matches / findFirst / forEach / reduce / collect.
        check(DoubleStream.of(1.0, 2.0, 3.0).anyMatch(x -> x == 2.0), "anyMatch");
        check(!DoubleStream.of(1.0, 2.0).anyMatch(x -> x == 9.0), "!anyMatch");
        check(DoubleStream.of(2.0, 4.0).allMatch(x -> x > 0.0), "allMatch");
        check(DoubleStream.of(2.0, 4.0).noneMatch(x -> x < 0.0), "noneMatch");
        checkEq(DoubleStream.of(4.0, 5.0).findFirst().getAsDouble(), 4.0, "findFirst");
        checkEq(DoubleStream.of(4.0, 5.0).findAny().getAsDouble(), 4.0, "findAny");
        double[] acc = new double[1];
        DoubleStream.of(1.0, 2.0, 3.0).forEach(v -> acc[0] += v);
        checkEq(acc[0], 6.0, "forEach");
        checkEq(DoubleStream.of(2.0, 3.0, 4.0).reduce(1.0, (a, b) -> a * b), 24.0, "reduce 2-arg");
        checkEq(DoubleStream.of(2.0, 3.0, 4.0).reduce((a, b) -> a + b).getAsDouble(), 9.0, "reduce 1-arg");
        check(!DoubleStream.empty().reduce((a, b) -> a + b).isPresent(), "reduce 1-arg empty");

        StringBuilder collected = DoubleStream.of(1.0, 2.0, 3.0)
                .collect(StringBuilder::new, (StringBuilder sb, double v) -> sb.append((int) v), StringBuilder::append);
        checkEq(collected.toString(), "123", "collect(Supplier, ObjDoubleConsumer, BiConsumer)");

        // Consumed stream throws IllegalStateException.
        DoubleStream used = DoubleStream.of(1.0);
        checkEq(used.count(), 1L, "first consume");
        boolean ise = false;
        try { used.sum(); } catch (IllegalStateException e) { ise = true; }
        check(ise, "reused stream throws ISE");

        // onClose / close / isParallel.
        int[] closed = new int[1];
        DoubleStream ds = DoubleStream.of(1.0, 2.0);
        check(!ds.isParallel(), "not parallel");
        ds.onClose(() -> closed[0] += 1);
        ds.close();
        checkEq(closed[0], 1, "onClose invoked on close");

        DoubleStream dsChained = DoubleStream.of(1.0, 2.0, 3.0);
        dsChained.onClose(() -> closed[0] += 10);
        dsChained.limit(1).close();
        checkEq(closed[0], 11, "chained onClose invoked on downstream close");
    }

    private static void testFloatingPointEdgeCases() {
        checkBits(DoubleStream.of(-0.0).sum(), 0.0, "sum(-0.0)");
        checkBits(DoubleStream.of(-0.0, -0.0).sum(), 0.0, "sum(-0.0, -0.0)");
        checkBits(DoubleStream.of(-0.0, +0.0).sum(), 0.0, "sum(-0.0, +0.0)");
        checkBits(DoubleStream.of(Double.NaN, 1.0).sum(), Double.NaN, "sum(NaN, 1)");
        checkBits(DoubleStream.of(Double.POSITIVE_INFINITY, Double.NEGATIVE_INFINITY).sum(), Double.NaN, "sum(+Inf, -Inf)");
        checkBits(DoubleStream.of(Double.POSITIVE_INFINITY, Double.POSITIVE_INFINITY).sum(), Double.POSITIVE_INFINITY, "sum(+Inf, +Inf)");
        checkBits(DoubleStream.of(Double.NEGATIVE_INFINITY, 1.0).sum(), Double.NEGATIVE_INFINITY, "sum(-Inf, 1)");
        checkEq(DoubleStream.of(1.0, 2.0, 3.0, 4.0).average().getAsDouble(), 2.5, "average");
        checkBits(DoubleStream.of(-0.0).average().getAsDouble(), 0.0, "avg(-0.0)");
        checkBits(DoubleStream.of(Double.NaN, 1.0).average().getAsDouble(), Double.NaN, "avg(NaN, 1)");
        checkBits(DoubleStream.of(-0.0, +0.0).min().getAsDouble(), -0.0, "min(-0, +0)");
        checkBits(DoubleStream.of(+0.0, -0.0).min().getAsDouble(), -0.0, "min(+0, -0)");
        checkBits(DoubleStream.of(-0.0, +0.0).max().getAsDouble(), 0.0, "max(-0, +0)");
        checkBits(DoubleStream.of(+0.0, -0.0).max().getAsDouble(), 0.0, "max(+0, -0)");
        checkBits(DoubleStream.of(1.0, Double.NaN).min().getAsDouble(), Double.NaN, "min(1, NaN)");
        checkBits(DoubleStream.of(Double.NaN, 1.0).min().getAsDouble(), Double.NaN, "min(NaN, 1)");
        checkBits(DoubleStream.of(1.0, Double.NaN).max().getAsDouble(), Double.NaN, "max(1, NaN)");
        // Kahan compensation across power-of-2 ULP boundaries.
        checkBits(DoubleStream.of(1.0, 1e-16).sum(), 1.0, "sum(1.0, 1e-16)");
        checkBits(DoubleStream.of(-1.0, -1e-16).sum(), -1.0, "sum(-1.0, -1e-16)");
        checkBits(DoubleStream.of(1.0, 1e-16).average().getAsDouble(), 0.5, "avg(1.0, 1e-16)");
        checkBits(DoubleStream.of(1.0, 1e-16, 1e-16).sum(), 1.0000000000000002, "sum(1.0, 1e-16, 1e-16)");
        checkBits(DoubleStream.of(1.0, 1.0 / (1L << 53)).sum(), 1.0, "sum(1.0, 2^-53)");
        checkBits(DoubleStream.of(2.0, 2e-16).sum(), 2.0, "sum(2.0, 2e-16)");
        checkBits(DoubleStream.of(0.5, 5e-17).sum(), 0.5, "sum(0.5, 5e-17)");
    }

    private static void testArraysSpliteratorAndIterator() {
        double[] a = new double[] {10.0, 20.0, 30.0, 40.0};
        check(Arrays.equals(Arrays.stream(a).toArray(), a), "Arrays.stream([D)");
        check(Arrays.equals(Arrays.stream(a, 1, 3).toArray(), new double[] {20.0, 30.0}), "Arrays.stream([DII)");

        Spliterator.OfDouble spl = Spliterators.spliterator(a, 1, 3, Spliterator.ORDERED);
        checkEq(spl.estimateSize(), 2L, "spl estimateSize");
        checkEq(spl.getExactSizeIfKnown(), 2L, "spl exactSize");
        check(spl.hasCharacteristics(Spliterator.ORDERED | Spliterator.SIZED), "spl chars");
        check(Arrays.equals(StreamSupport.doubleStream(spl, false).toArray(), new double[] {20.0, 30.0}), "StreamSupport.doubleStream");

        Spliterator.OfDouble spl2 = DoubleStream.of(1.0, 2.0, 3.0).spliterator();
        double[] first = new double[1];
        check(spl2.tryAdvance((double v) -> first[0] = v), "spl2 tryAdvance");
        checkEq(first[0], 1.0, "spl2 first");
        List<Double> rest = new ArrayList<>();
        spl2.forEachRemaining((double v) -> rest.add(v));
        checkEq(rest, Arrays.asList(2.0, 3.0), "spl2 forEachRemaining");

        PrimitiveIterator.OfDouble it = Spliterators.iterator(Spliterators.spliterator(a, 1, 3, 0));
        check(it.hasNext(), "it hasNext 1");
        checkEq(it.nextDouble(), 20.0, "it nextDouble 1");
        check(it.hasNext(), "it hasNext 2");
        checkEq(it.nextDouble(), 30.0, "it nextDouble 2");
        check(!it.hasNext(), "it exhausted");

        PrimitiveIterator.OfDouble lazyIt = DoubleStream.iterate(5.0, x -> x + 5.0).iterator();
        checkEq(lazyIt.nextDouble(), 5.0, "lazyIt 1");
        checkEq(lazyIt.nextDouble(), 10.0, "lazyIt 2");
    }

    public static void main(String[] args) {
        testOptionalDouble();
        testMapToDoubleAndCoreOps();
        testFloatingPointEdgeCases();
        testArraysSpliteratorAndIterator();
        System.out.println("FR50_DOUBLE_STREAM_OK");
    }
}
