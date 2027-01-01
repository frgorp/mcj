import java.net.URL;
import java.net.URLClassLoader;

public class Fr48ClassLoaderTest {
    static class MyCL extends ClassLoader {
        final String tag;

        MyCL() {
            super();
            this.tag = "default";
        }

        MyCL(ClassLoader parent) {
            super(parent);
            this.tag = "parent";
        }

        MyCL(ClassLoader parent, String tag) {
            super(parent);
            this.tag = tag;
        }
    }

    static void check(boolean ok, String msg) {
        if (!ok) {
            throw new AssertionError("FAIL: " + msg);
        }
    }

    static int walkDepth(ClassLoader start) {
        int depth = 0;
        for (ClassLoader cur = start; cur != null; cur = cur.getParent()) {
            depth++;
            check(depth < 16, "parent cycle detected");
        }
        return depth;
    }

    public static void main(String[] args) throws Exception {
        ClassLoader sys = ClassLoader.getSystemClassLoader();
        ClassLoader plat = ClassLoader.getPlatformClassLoader();
        check(sys != null, "system loader non-null");
        check(plat != null, "platform loader non-null");

        MyCL cDefault = new MyCL();
        check(cDefault.getParent() == sys, "super() parent == system");
        check("default".equals(cDefault.tag), "super() field");

        MyCL cNull = new MyCL(null);
        check(cNull.getParent() == null, "super(null) parent == null");
        check("parent".equals(cNull.tag), "super(null) field");

        MyCL cPlat = new MyCL(plat);
        check(cPlat.getParent() == plat, "super(plat) parent == plat");

        MyCL cChain = new MyCL(cPlat, "chain");
        check(cChain.getParent() == cPlat, "chained parent");
        check(cChain.getParent().getParent() == plat, "chained grandparent");
        check("chain".equals(cChain.tag), "chained field");

        final String captured = "anon-cap";
        ClassLoader anon = new ClassLoader(plat) {
            @Override
            public String toString() {
                return captured;
            }
        };
        check(anon.getParent() == plat, "anon super(plat)");
        check("anon-cap".equals(anon.toString()), "anon captured field");

        try (URLClassLoader uDefault = new URLClassLoader(new URL[0]);
             URLClassLoader uParent = new URLClassLoader(new URL[0], anon);
             URLClassLoader uNull = new URLClassLoader(new URL[0], null)) {
            check(uDefault.getParent() == sys, "URLClassLoader(urls) parent == system");
            check(uParent.getParent() == anon, "URLClassLoader(urls, parent) parent == anon");
            check(uParent.getParent().getParent() == plat, "URLClassLoader grandparent");
            check(uNull.getParent() == null, "URLClassLoader(urls, null) parent == null");
            check(walkDepth(uParent) >= 3, "URLClassLoader parent chain terminates");
            check(walkDepth(uNull) == 1, "null-parent URLClassLoader depth == 1");
        }

        check(walkDepth(cNull) == 1, "null-parent MyCL depth == 1");
        check(walkDepth(cChain) >= 3, "chained MyCL parent chain terminates");
        check(walkDepth(sys) >= 1, "system loader chain terminates");
        check(walkDepth(plat) >= 1, "platform loader chain terminates");

        System.out.println("FR48_CLASSLOADER_OK");
    }
}
