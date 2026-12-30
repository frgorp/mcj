// JVM_ARGS: -ea
import java.lang.annotation.Retention;
import java.lang.annotation.RetentionPolicy;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.lang.reflect.Parameter;
import static java.lang.Math.PI;
import static java.lang.Math.abs;

@Retention(RetentionPolicy.RUNTIME)
@interface SubAnno {
    String tag();
}

@Retention(RetentionPolicy.RUNTIME)
@interface Meta {
    String value();
    int count() default 7;
    boolean flag() default true;
    Class<?> type() default Object.class;
    RetentionPolicy pol() default RetentionPolicy.RUNTIME;
    String[] tags() default {};
    SubAnno sub() default @SubAnno(tag = "def");
}

@Retention(RetentionPolicy.CLASS)
@interface ClassOnly {}

@Meta(value = "cls", count = 3, flag = false, type = String.class, pol = RetentionPolicy.SOURCE, tags = {"x", "y"}, sub = @SubAnno(tag = "hi"))
@ClassOnly
public class AnnotationsAndControlFlowTest {
    @Meta("fld")
    volatile transient int shared = 1;

    static int initOrder = 0;
    static { initOrder = initOrder * 10 + 1; }
    { initOrder = initOrder * 10 + 2; }

    AnnotationsAndControlFlowTest() {
        this(5);
        initOrder = initOrder * 10 + 4;
    }
    AnnotationsAndControlFlowTest(int v) {
        this.shared = v;
        initOrder = initOrder * 10 + 3;
    }

    @Meta("mth")
    public void annotated(@Meta("p0") int a, String b) {}

    static class Outer {
        int v = 10;
        class Inner {
            int v = 20;
            int getBoth() { return v + Outer.this.v; }
        }
    }

    static String syncAndFinallyReturn(Object lock, StringBuilder sb) {
        synchronized (lock) {
            try {
                sb.append("body;");
                return "ret";
            } finally {
                sb.append("fin;");
            }
        }
    }

    static void labeledBreakThroughFinally(Object lock, StringBuilder sb) {
        outer:
        for (int i = 0; i < 3; i++) {
            synchronized (lock) {
                try {
                    if (i == 1) break outer;
                    sb.append("i=" + i + ";");
                } finally {
                    sb.append("F" + i + ";");
                }
            }
        }
    }

    static String multiCatch(int k) {
        try {
            if (k == 1) throw new IllegalArgumentException("ia");
            if (k == 2) throw new ArithmeticException("ae");
            return "ok";
        } catch (IllegalArgumentException | ArithmeticException e) {
            return "caught:" + e.getMessage();
        }
    }

    static int finallyThrows(StringBuilder sb) {
        try {
            sb.append("t;");
            throw new RuntimeException("from-try");
        } finally {
            sb.append("f;");
            if (sb.length() > 0) throw new IllegalStateException("from-fin");
        }
    }

    public static void main(String[] args) throws Exception {
        Class<?> c = AnnotationsAndControlFlowTest.class;
        Meta cm = c.getAnnotation(Meta.class);
        System.out.println("clsAnno=" + cm.value() + "," + cm.count() + "," + cm.flag() + "," + cm.type().getSimpleName() + "," + cm.pol() + "," + cm.tags().length + "," + cm.sub().tag());
        System.out.println("classOnlyVis=" + c.isAnnotationPresent(ClassOnly.class));

        Field f = c.getDeclaredField("shared");
        Meta fm = f.getAnnotation(Meta.class);
        System.out.println("fldAnno=" + fm.value() + ",defCount=" + fm.count() + ",defFlag=" + fm.flag() + ",defSub=" + fm.sub().tag());

        Method m = c.getDeclaredMethod("annotated", int.class, String.class);
        System.out.println("mthAnno=" + m.getAnnotation(Meta.class).value());
        Parameter[] ps = m.getParameters();
        System.out.println("p0Anno=" + ps[0].getAnnotation(Meta.class).value() + ",p1=" + ps[1].isAnnotationPresent(Meta.class));

        // Static imports
        System.out.println("stimp=" + abs(-42) + "," + (PI > 3.14));

        // Init order & ctor chaining
        AnnotationsAndControlFlowTest inst = new AnnotationsAndControlFlowTest();
        System.out.println("init=" + initOrder + ",shared=" + inst.shared);

        // Outer.this
        Outer o = new Outer();
        System.out.println("outerThis=" + o.new Inner().getBoth());

        // Assert (enabled via -ea)
        assert 2 + 2 == 4;
        try {
            assert false : "bad-assert";
            System.out.println("FAIL-ASSERT");
        } catch (AssertionError e) {
            System.out.println("assert=" + e.getMessage());
        }

        // Sync + finally unwind on return & labeled break (and monitor is released!)
        Object lock = new Object();
        StringBuilder sb = new StringBuilder();
        System.out.println(syncAndFinallyReturn(lock, sb) + "|" + sb + "|held=" + Thread.holdsLock(lock));
        sb.setLength(0);
        labeledBreakThroughFinally(lock, sb);
        System.out.println(sb + "|held=" + Thread.holdsLock(lock));

        // Multi-catch
        System.out.println(multiCatch(1) + "|" + multiCatch(2) + "|" + multiCatch(3));

        // Finally throwing must NOT re-enter finally!
        sb.setLength(0);
        try {
            finallyThrows(sb);
        } catch (IllegalStateException e) {
            System.out.println("finThrow=" + e.getMessage() + "|" + sb);
        }

        // Do-while
        int dw = 0;
        do { dw++; } while (dw < 3);
        System.out.println("dw=" + dw);
    }
}
