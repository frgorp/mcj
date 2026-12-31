import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.function.Function;
import java.util.function.Predicate;

@SuppressWarnings({"deprecation", "unchecked"})
public class ProxyTest {
    public interface Parent { int value(); }
    public interface Service extends Parent {
        double mix(boolean z, byte b, char c, short s, int i, long j, float f, double d, String[] labels);
        void ping();
        default int fallback() { return -1; }
        String echo(String text);
    }
    public interface Other { int value(); long stamp(); }
    public interface Getter { int get(); }

    private static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
    }

    // No direct Java call to invoke: RTA must retain the native callback.
    static final class Handler implements InvocationHandler {
        boolean pinged;
        public Object invoke(Object p, Method m, Object[] a) {
            String name = m.getName();
            Class<?> owner = m.getDeclaringClass();
            check(Proxy.getInvocationHandler(p) == this, "receiver");
            if (owner == Object.class) {
                if (name.equals("equals")) return p == a[0];
                check(a == null, "Object args");
                if (name.equals("hashCode")) return 42;
                if (name.equals("toString")) return "proxy!";
            }
            if (name.equals("mix")) {
                Class<?>[] t = m.getParameterTypes();
                check(owner == Service.class && m.getReturnType() == double.class, "mix owner/return");
                check(t.length == 9 && t[0] == boolean.class && t[5] == long.class
                        && t[8] == String[].class, "parameter types");
                check(a.length == 9 && (Boolean)a[0] && (Byte)a[1] == -4 && (Character)a[2] == 'z'
                        && (Short)a[3] == 250 && (Integer)a[4] == -23 && (Long)a[5] == 10000000000L
                        && (Float)a[6] == 1.5f && ((String[])a[8])[0].equals("arg"), "mixed args");
                return (Double)a[7] + 2.0;
            }
            if (name.equals("echo")) return a[0];
            check(a == null, "zero args");
            if (name.equals("ping")) { pinged = true; return 1; }
            if (name.equals("fallback")) return 6;
            if (name.equals("value")) return owner == Parent.class ? 7 : 8;
            if (name.equals("stamp") && owner == Other.class) return 10000000001L;
            throw new AssertionError(name);
        }
    }

    private static Getter captured(final String token) {
        return (Getter) Proxy.newProxyInstance(Getter.class.getClassLoader(), new Class<?>[]{Getter.class},
                (p, m, a) -> token.length());
    }

    private static void stress() {
        Getter id = captured(new String("stay alive"));
        for (int i = 0; i < 16; i++) {
            for (int j = 0; j < 500; j++) check(id.get() == 10, "handler GC");
            System.gc();
        }
        check(id.get() == 10, "after GC");
    }

    public static void main(String[] args) throws Exception {
        ClassLoader loader = ProxyTest.class.getClassLoader();
        Class<?>[] types = {Service.class, Other.class};
        Handler h = new Handler();
        Object p = Proxy.newProxyInstance(loader, types, h);
        Class<?> pc = p.getClass();
        check(Proxy.isProxyClass(pc) && !Proxy.isProxyClass(Proxy.class), "isProxyClass");
        check(pc.getSuperclass() == Proxy.class && pc.getClassLoader() == loader, "super/loader");
        check(p instanceof Parent && p instanceof Service && p instanceof Other && p instanceof Proxy
                && !(p instanceof Getter) && Service.class.isInstance(p), "instanceof");
        check(pc == Proxy.getProxyClass(loader, Service.class, Other.class), "cache");
        Class<?> reverse = Proxy.getProxyClass(loader, Other.class, Service.class);
        check(pc != reverse, "interface order");
        check(pc.getInterfaces()[0] == Service.class && pc.getInterfaces()[1] == Other.class, "interfaces");
        check(Proxy.getInvocationHandler(p) == h, "handler");
        check(p.toString().equals("proxy!") && p.hashCode() == 42 && p.equals(p) && !p.equals(h), "Object");
        Service s = (Service)p;
        s.ping();
        check(h.pinged && s.fallback() == 6 && s.echo("hello").equals("hello"), "service");
        check(s.mix(true, (byte)-4, 'z', (short)250, -23, 10000000000L, 1.5f, 2.25,
                new String[]{"arg"}) == 4.25, "mix");
        check(((Other)p).stamp() == 10000000001L && ((Other)p).value() == 7, "duplicate method");
        Other reversed = (Other)reverse.getConstructor(InvocationHandler.class).newInstance(h);
        check(reversed.value() == 8, "constructor");
        check(Service.class.getMethod("echo", String.class).invoke(s, "via reflection").equals("via reflection"), "invoke");

        Function<String, String> fn = (Function<String, String>) Proxy.newProxyInstance(null,
                new Class<?>[]{Runnable.class, Function.class}, (q, m, a) -> {
                    check(m.getDeclaringClass() == Function.class, "builtin owner");
                    return m.getName() + a[0];
                });
        check(fn.apply("!").equals("apply!"), "builtin lambda");
        ArrayList<String> values = new ArrayList<>();
        values.add("two");
        values.add("one");
        Comparator<String> cmp = (Comparator<String>) Proxy.newProxyInstance(null,
                new Class<?>[]{Comparator.class}, (q, m, a) -> ((String) a[0]).compareTo((String) a[1]));
        values.sort(cmp);
        check(values.get(0).equals("one"), "native sort callback");
        Predicate<String> predicate = (Predicate<String>) Proxy.newProxyInstance(null,
                new Class<?>[]{Predicate.class}, (q, m, a) -> a[0].equals("two"));
        check(values.stream().filter(predicate).count() == 1, "native filter callback");
        check(fn.getClass() != Proxy.getProxyClass(loader, Runnable.class, Function.class), "loader key");
        try {
            Proxy.getProxyClass(loader, String.class);
            throw new AssertionError("not an interface");
        } catch (IllegalArgumentException ok) {}
        try {
            Proxy.getProxyClass(loader, Service.class, Service.class);
            throw new AssertionError("duplicate");
        } catch (IllegalArgumentException ok) {}
        try {
            Proxy.getInvocationHandler(h);
            throw new AssertionError("handler on non-proxy");
        } catch (IllegalArgumentException ok) {}
        try {
            ((Getter) Proxy.newProxyInstance(loader, new Class<?>[]{Getter.class}, (q,m,a) -> null)).get();
            throw new AssertionError("null primitive");
        } catch (NullPointerException ok) {}
        try {
            ((Getter) Proxy.newProxyInstance(loader, new Class<?>[]{Getter.class}, (q,m,a) -> 1L)).get();
            throw new AssertionError("wrong primitive wrapper");
        } catch (ClassCastException ok) {}
        Getter target = () -> 13;
        Getter delegate = (Getter)Proxy.newProxyInstance(loader, new Class<?>[]{Getter.class},
                (q, m, a) -> m.invoke(target, a));
        check(delegate.get() == 13, "delegation");

        Class<?>[] observed = new Class<?>[4];
        Thread[] workers = new Thread[observed.length];
        for (int i = 0; i < workers.length; i++) {
            final int index = i;
            workers[i] = new Thread(() -> observed[index] = Proxy.getProxyClass(loader, Getter.class, Parent.class));
            workers[i].start();
        }
        for (Thread worker : workers) worker.join();
        for (Class<?> observedClass : observed) {
            check(observedClass != null && observedClass == observed[0], "concurrent cache");
        }
        stress();
        System.out.println("PASS: proxy");
    }
}
