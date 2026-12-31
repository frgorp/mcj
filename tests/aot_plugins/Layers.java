import java.io.File;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.file.Files;
import java.util.ServiceLoader;

/** Shared oracle for JDK 17 and the opt-in developer plugin host. */
public final class Layers {
    public interface Job { int call(); }

    static class Loader extends URLClassLoader {
        Loader(URL[] urls, ClassLoader parent) { super(urls, parent); }
        void append(URL url) { addURL(url); }
    }
    static class Bytes extends ClassLoader {
        Class<?> add(String name) throws Exception {
            byte[] b = Files.readAllBytes(new File("bytes/" + name + ".class").toPath());
            return defineClass(name, b, 0, b.length);
        }
    }

    static URL url(String file) throws Exception { return new File(file).toURI().toURL(); }
    static Job create(ClassLoader loader, String name) throws Exception {
        return (Job) Class.forName(name, true, loader).getDeclaredConstructor().newInstance();
    }
    static void check(boolean ok) { if (!ok) throw new AssertionError(); }

    public static void main(String[] args) throws Exception {
        ClassLoader app = Layers.class.getClassLoader();
        Loader bundle = new Loader(new URL[]{url("entry.jar")}, app);
        bundle.append(url("dep.jar"));
        check(create(bundle, "Entry").call() == 18);
        check(ServiceLoader.load(Job.class, bundle).iterator().next().call() == 17);
        if (args.length > 0) {
            boolean rejected = false;
            try { bundle.append(url("parent.jar")); }
            catch (UnsupportedOperationException expected) { rejected = true; }
            check(rejected);
        }
        URLClassLoader parent = new URLClassLoader(new URL[]{url("parent.jar")}, app);
        URLClassLoader left = new URLClassLoader(new URL[]{url("left.jar")}, parent);
        URLClassLoader right = new URLClassLoader(new URL[]{url("right.jar")}, parent);
        Job l = create(left, "Derived");
        Job r = create(right, "Derived");
        check(l.call() == 49 && r.call() == 51 && l.call() == 49);
        check(left.loadClass("Base") == parent.loadClass("Base"));
        check(l.getClass().getClassLoader() == left && r.getClass().getClassLoader() == right);
        check(left.loadClass("Helper") != right.loadClass("Helper"));
        URLClassLoader grandchild = new URLClassLoader(new URL[]{url("tail.jar")}, left);
        check(create(grandchild, "Tail").call() == 50);
        Bytes bytes = new Bytes();
        bytes.add("Base");
        check(((Job) bytes.add("Raw").getDeclaredConstructor().newInstance()).call() == 46);
        System.out.println("LAYERS_OK");
    }
}
