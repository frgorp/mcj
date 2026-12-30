import org.junit.*;
import org.junit.runner.*;
import static org.hamcrest.CoreMatchers.*;
import static org.hamcrest.MatcherAssert.assertThat;

public class JUnit4Driver {
    public static class SampleTests {
        private int base;
        @Before public void setUp() { base = 10; }
        @Test public void testAdd() { Assert.assertEquals(15, base + 5); }
        @Test public void testHamcrest() { assertThat("mcj-aot", startsWith("mcj")); }
        @Test(expected = ArithmeticException.class)
        public void testDivZero() { int x = 1 / (base - 10); Assert.assertEquals(0, x); }
    }

    public static void main(String[] args) {
        Result r = JUnitCore.runClasses(SampleTests.class);
        System.out.println("run=" + r.getRunCount() + ",fail=" + r.getFailureCount() + ",ok=" + r.wasSuccessful());
    }
}
