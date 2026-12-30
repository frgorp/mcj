import org.junit.Test;
import org.junit.runner.Description;
import org.junit.runner.JUnitCore;
import org.junit.runner.Request;
import org.junit.runner.Result;
import org.junit.runner.RunWith;
import org.junit.runner.manipulation.Filter;
import org.junit.runner.notification.Failure;
import org.junit.runner.notification.RunListener;

import java.io.File;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

/**
 * Lightweight standalone JUnit 4 test runner for `mcj test`.
 * Discovers @Test / @RunWith classes under a compiled test-classes directory,
 * supports substring filtering on class or class#method, and executes via JUnitCore
 * (compatible with JUnit 4, Robolectric AndroidJUnit4, Compose UI tests, and Roborazzi).
 */
public final class McjJUnitRunner {

    private static void findClassNames(File root, File dir, List<String> out) {
        File[] files = dir.listFiles();
        if (files == null) return;
        for (File f : files) {
            if (f.isDirectory()) {
                findClassNames(root, f, out);
            } else if (f.getName().endsWith(".class") && !f.getName().contains("$")) {
                String rel = root.toURI().relativize(f.toURI()).getPath();
                String cls = rel.substring(0, rel.length() - 6).replace('/', '.');
                out.add(cls);
            }
        }
    }

    private static boolean hasTestMethods(Class<?> cls) {
        if (Modifier.isAbstract(cls.getModifiers()) || cls.isInterface()) return false;
        for (Method m : cls.getMethods()) {
            if (m.isAnnotationPresent(Test.class)) return true;
        }
        return cls.isAnnotationPresent(RunWith.class);
    }

    public static void main(String[] args) throws Exception {
        if (args.length < 1) {
            System.err.println("Usage: McjJUnitRunner <test-classes-dir> [--filter <pattern>]");
            System.exit(2);
        }
        File testDir = new File(args[0]);
        String filterPat = null;
        for (int i = 1; i < args.length; i++) {
            if ("--filter".equals(args[i]) && i + 1 < args.length) {
                filterPat = args[++i];
            }
        }

        List<String> names = new ArrayList<>();
        findClassNames(testDir, testDir, names);
        Collections.sort(names);

        ClassLoader cl = Thread.currentThread().getContextClassLoader();
        List<Class<?>> testClasses = new ArrayList<>();
        for (String name : names) {
            try {
                Class<?> c = Class.forName(name, false, cl);
                if (!hasTestMethods(c)) continue;
                if (filterPat != null && !filterPat.isEmpty()) {
                    // Keep class if class name matches OR any test method matches "Class#method" or method name
                    boolean match = name.contains(filterPat);
                    if (!match) {
                        for (Method m : c.getMethods()) {
                            if (m.isAnnotationPresent(Test.class)) {
                                if (m.getName().contains(filterPat) || (name + "#" + m.getName()).contains(filterPat)
                                    || (c.getSimpleName() + "." + m.getName()).contains(filterPat)) {
                                    match = true;
                                    break;
                                }
                            }
                        }
                    }
                    if (!match) continue;
                }
                testClasses.add(c);
            } catch (Throwable t) {
                // Skip helper classes that can't be loaded as tests
            }
        }

        if (testClasses.isEmpty()) {
            System.err.println("mcj test: no matching JUnit test classes found" +
                    (filterPat != null ? " for filter '" + filterPat + "'" : ""));
            System.exit(1);
        }

        final String finalFilter = filterPat;
        Request req = Request.classes(testClasses.toArray(new Class<?>[0]));
        if (finalFilter != null && !finalFilter.isEmpty()) {
            req = req.filterWith(new Filter() {
                @Override
                public boolean shouldRun(Description d) {
                    if (d.isSuite()) {
                        for (Description ch : d.getChildren()) {
                            if (shouldRun(ch)) return true;
                        }
                        return false;
                    }
                    String cn = d.getClassName() != null ? d.getClassName() : "";
                    String mn = d.getMethodName() != null ? d.getMethodName() : "";
                    String simple = cn.contains(".") ? cn.substring(cn.lastIndexOf('.') + 1) : cn;
                    return cn.contains(finalFilter) || mn.contains(finalFilter) ||
                           (cn + "#" + mn).contains(finalFilter) || (simple + "." + mn).contains(finalFilter) ||
                           (simple + "#" + mn).contains(finalFilter);
                }
                @Override
                public String describe() { return "filter " + finalFilter; }
            });
        }

        long t0 = System.currentTimeMillis();
        JUnitCore core = new JUnitCore();
        final int[] passed = {0};
        final int[] failed = {0};
        final int[] ignored = {0};

        core.addListener(new RunListener() {
            private long testStart;
            private boolean curFailed;

            @Override
            public void testStarted(Description d) {
                testStart = System.currentTimeMillis();
                curFailed = false;
            }
            @Override
            public void testFailure(Failure f) {
                curFailed = true;
                failed[0]++;
                long dt = System.currentTimeMillis() - testStart;
                System.out.println("  FAIL  " + f.getDescription().getClassName() + "#" +
                        f.getDescription().getMethodName() + " (" + dt + " ms)");
                System.out.println("        " + f.getMessage());
            }
            @Override
            public void testIgnored(Description d) {
                ignored[0]++;
                System.out.println("  SKIP  " + d.getClassName() + "#" + d.getMethodName());
            }
            @Override
            public void testFinished(Description d) {
                if (!curFailed) {
                    passed[0]++;
                    long dt = System.currentTimeMillis() - testStart;
                    System.out.println("  PASS  " + d.getClassName() + "#" + d.getMethodName() + " (" + dt + " ms)");
                }
            }
        });

        Result result = core.run(req);
        long totalMs = System.currentTimeMillis() - t0;

        if (!result.wasSuccessful()) {
            System.out.println("\n--- Failure Details ---");
            for (Failure f : result.getFailures()) {
                System.out.println(f.getTestHeader());
                System.out.println(f.getTrace());
            }
        }

        System.out.println("\n[mcj test] " + result.getRunCount() + " run, " + passed[0] + " passed, " +
                result.getFailureCount() + " failed, " + ignored[0] + " skipped in " + totalMs + " ms");
        System.exit(result.wasSuccessful() ? 0 : 1);
    }
}
