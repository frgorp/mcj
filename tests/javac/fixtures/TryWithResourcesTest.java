import java.util.ArrayList;
import java.util.List;

public class TryWithResourcesTest {
    static List<String> log = new ArrayList<>();

    static class Res implements AutoCloseable {
        final String name;
        final boolean throwOnClose;
        Res(String name, boolean throwOnClose) {
            this.name = name;
            this.throwOnClose = throwOnClose;
            log.add("open:" + name);
        }
        Res(String name, boolean throwOnOpen, boolean throwOnClose) {
            this.name = name;
            this.throwOnClose = throwOnClose;
            log.add("open:" + name);
            if (throwOnOpen) throw new RuntimeException("openfail:" + name);
        }
        @Override
        public void close() {
            log.add("close:" + name);
            if (throwOnClose) throw new RuntimeException("closefail:" + name);
        }
    }

    static String testReturn() {
        try (Res a = new Res("r1", false); Res b = new Res("r2", false)) {
            log.add("body-ret");
            return "ok:" + a.name + "," + b.name;
        } finally {
            log.add("fin-ret");
        }
    }

    static void testBreakContinue() {
        for (int i = 0; i < 3; i++) {
            try (Res r = new Res("loop" + i, false)) {
                if (i == 0) continue;
                if (i == 1) break;
                log.add("unreachable");
            }
        }
    }

    static void testJava9EffectivelyFinal() {
        final Res a = new Res("ef1", false);
        Res b = new Res("ef2", false);
        try (a; b) {
            log.add("ef-body:" + a.name + ":" + b.name);
        }
    }

    public static void main(String[] args) {
        // 1. Multiple resources reverse close order + null resource
        try (Res a = new Res("a", false); Res n = null; Res b = new Res("b", false)) {
            log.add("body1:" + (n == null));
        }

        // 2. Primary exception + suppressed exceptions from close() in reverse order
        try {
            try (Res a = new Res("sa", true); Res b = new Res("sb", true)) {
                throw new RuntimeException("primary");
            }
        } catch (RuntimeException e) {
            log.add("caught:" + e.getMessage());
            Throwable[] sups = e.getSuppressed();
            log.add("sup-cnt:" + sups.length);
            for (Throwable s : sups) log.add("sup:" + s.getMessage());
        }

        // 3. Normal body, close() of inner throws, outer close() throws -> suppressed on inner's!
        try {
            try (Res a = new Res("ca", true); Res b = new Res("cb", true)) {
                log.add("body3");
            }
        } catch (RuntimeException e) {
            log.add("c3:" + e.getMessage() + ":sup=" + e.getSuppressed().length + ":" + e.getSuppressed()[0].getMessage());
        }

        // 4. Second resource constructor throws -> first resource MUST close!
        try {
            try (Res a = new Res("ia", true); Res b = new Res("ib", true, false)) {
                log.add("never");
            }
        } catch (RuntimeException e) {
            log.add("c4:" + e.getMessage() + ":sup=" + e.getSuppressed().length + ":" + e.getSuppressed()[0].getMessage());
        }

        // 5. Return & finally ordering (close before finally!)
        log.add("ret=" + testReturn());

        // 6. Break & continue inside loop close resources
        testBreakContinue();

        // 7. Java 9+ effectively final resource vars
        testJava9EffectivelyFinal();

        // 8. TWR with catch + finally: resources close BEFORE catch runs
        try (Res a = new Res("cf", false)) {
            throw new IllegalArgumentException("boom");
        } catch (IllegalArgumentException e) {
            log.add("cf-catch:" + e.getMessage());
        } finally {
            log.add("cf-fin");
        }

        for (String s : log) System.out.println(s);
    }
}
