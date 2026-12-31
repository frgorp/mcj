import java.io.File;
import java.io.InputStream;
import java.net.URI;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.file.ClosedFileSystemException;
import java.nio.file.DirectoryStream;
import java.nio.file.FileSystem;
import java.nio.file.FileSystemNotFoundException;
import java.nio.file.FileSystems;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.attribute.BasicFileAttributes;
import java.util.Collections;
import java.util.HashMap;
import java.util.Map;
import java.util.stream.Stream;

public class JrtFsTest {
    public static void main(String[] args) throws Exception {
        if (args.length < 1) {
            throw new IllegalArgumentException("Usage: JrtFsTest <jdk-home> [no-jmods-dir]");
        }
        Path jdkHome = Paths.get(args[0]);
        Path jrtFsJar = jdkHome.resolve("lib").resolve("jrt-fs.jar");
        if (!Files.exists(jrtFsJar)) {
            throw new AssertionError("Missing jrt-fs.jar at " + jrtFsJar);
        }

        // 1. URL / URI / File.toURI round-trip & URLClassLoader metadata stub
        URI uri = jrtFsJar.toUri();
        URL url = uri.toURL();
        if (!"file".equals(url.getProtocol())) throw new AssertionError("bad protocol: " + url.getProtocol());
        if (!url.getPath().endsWith("/lib/jrt-fs.jar")) throw new AssertionError("bad path: " + url.getPath());
        if (!"file".equals(url.toURI().getScheme())) throw new AssertionError("bad url.toURI");
        URI fileUri = new File(jrtFsJar.toString()).toURI();
        if (!"file".equals(fileUri.getScheme())) throw new AssertionError("bad File.toURI");

        URLClassLoader cl = new URLClassLoader(new URL[] { url });
        URL[] gotUrls = cl.getURLs();
        if (gotUrls.length != 1) throw new AssertionError("expected 1 url, got " + gotUrls.length);
        // Mutating returned array must not mutate URLClassLoader
        gotUrls[0] = null;
        if (cl.getURLs()[0] == null) throw new AssertionError("getURLs was not cloned");

        // Closed-world: loadClass on unknown class throws ClassNotFoundException
        boolean threwCnfe = false;
        try {
            cl.loadClass("com.example.DoesNotExist");
        } catch (ClassNotFoundException e) {
            threwCnfe = true;
        }
        if (!threwCnfe) throw new AssertionError("expected ClassNotFoundException");

        // 2. Open jrt:/ via URLClassLoader (exact R8 JdkClassFileProvider pattern)
        FileSystem jrt = FileSystems.newFileSystem(URI.create("jrt:/"), Collections.emptyMap(), cl);
        if (!jrt.isOpen()) throw new AssertionError("expected open");
        if (!jrt.isReadOnly()) throw new AssertionError("expected read-only");
        if (!"/".equals(jrt.getSeparator())) throw new AssertionError("expected / separator");

        int rootCount = 0;
        for (Path r : jrt.getRootDirectories()) {
            if ("/".equals(r.toString())) rootCount++;
        }
        if (rootCount != 1) throw new AssertionError("expected 1 root /, got " + rootCount);

        // Path operations on jrt:/
        Path modules = jrt.getPath("/modules");
        if (!Files.exists(modules) || !Files.isDirectory(modules) || Files.isRegularFile(modules)) {
            throw new AssertionError("/modules should be a directory");
        }
        if (modules.getFileSystem() != jrt) throw new AssertionError("getFileSystem mismatch");
        if (!"jrt:/".equals(modules.toUri().toString())) throw new AssertionError("modules URI: " + modules.toUri());

        Path objAbs = jrt.getPath("/modules", "java.base", "java/lang/Object.class");
        if (!objAbs.isAbsolute()) throw new AssertionError("expected absolute");
        if (objAbs.getNameCount() != 5) throw new AssertionError("nameCount=" + objAbs.getNameCount());
        if (!"java.base".equals(objAbs.getName(1).toString())) throw new AssertionError("name(1)=" + objAbs.getName(1));
        if (!"Object.class".equals(objAbs.getFileName().toString())) throw new AssertionError("fileName=" + objAbs.getFileName());
        if (!"java/lang".equals(objAbs.subpath(2, 4).toString())) throw new AssertionError("subpath=" + objAbs.subpath(2, 4));
        if (!"/modules/java.base/java/lang".equals(objAbs.getParent().toString())) throw new AssertionError("parent=" + objAbs.getParent());
        if (!"jrt:/java.base/java/lang/Object.class".equals(objAbs.toUri().toString())) {
            throw new AssertionError("obj URI=" + objAbs.toUri());
        }

        // Relative path (exact R8 getProgramResource pattern: fs.getPath("modules", mod, rel))
        Path objRel = jrt.getPath("modules", "java.base", "java/lang/Object.class");
        if (!Files.exists(objRel) || !Files.isRegularFile(objRel)) throw new AssertionError("objRel missing");
        byte[] bytes = Files.readAllBytes(objRel);
        if (bytes.length < 100 || (bytes[0] & 0xFF) != 0xCA || (bytes[1] & 0xFF) != 0xFE ||
            (bytes[2] & 0xFF) != 0xBA || (bytes[3] & 0xFF) != 0xBE) {
            throw new AssertionError("Object.class bad magic/len=" + bytes.length);
        }
        if (Files.size(objRel) != bytes.length) throw new AssertionError("size mismatch");

        // newInputStream parity
        byte[] streamBytes;
        try (InputStream is = Files.newInputStream(objAbs)) {
            streamBytes = is.readAllBytes();
        }
        if (streamBytes.length != bytes.length) throw new AssertionError("stream length mismatch");

        // readAttributes
        BasicFileAttributes attrs = Files.readAttributes(objAbs, BasicFileAttributes.class);
        if (!attrs.isRegularFile() || attrs.isDirectory() || attrs.size() != bytes.length) {
            throw new AssertionError("bad BasicFileAttributes for file");
        }
        BasicFileAttributes dirAttrs = Files.readAttributes(jrt.getPath("/modules/java.base"), BasicFileAttributes.class);
        if (!dirAttrs.isDirectory() || dirAttrs.isRegularFile()) {
            throw new AssertionError("bad BasicFileAttributes for dir");
        }

        // module-info.class & /packages
        Path modInfo = jrt.getPath("/modules/java.base/module-info.class");
        if (!Files.isRegularFile(modInfo)) throw new AssertionError("module-info.class missing");
        if (!Files.isDirectory(jrt.getPath("/packages/java.lang/java.base"))) {
            throw new AssertionError("/packages/java.lang/java.base missing");
        }

        // newDirectoryStream & Files.list
        boolean sawJavaBase = false;
        try (DirectoryStream<Path> ds = Files.newDirectoryStream(modules)) {
            for (Path p : ds) {
                if ("/modules/java.base".equals(p.toString())) sawJavaBase = true;
            }
        }
        if (!sawJavaBase) throw new AssertionError("java.base missing in DirectoryStream");

        long listCount;
        try (Stream<Path> s = Files.list(modules)) {
            listCount = s.count();
        }
        if (listCount < 10) throw new AssertionError("too few modules: " + listCount);

        // Files.walk on /modules/java.logging (fast)
        int[] walkClasses = {0};
        boolean[] sawLogger = {false};
        try (Stream<Path> w = Files.walk(jrt.getPath("/modules/java.logging"))) {
            w.forEach(p -> {
                String fn = p.getFileName().toString();
                if (fn.endsWith(".class") && !fn.equals("module-info.class")) {
                    walkClasses[0]++;
                }
                if ("/modules/java.logging/java/util/logging/Logger.class".equals(p.toString())) {
                    sawLogger[0] = true;
                }
            });
        }
        if (walkClasses[0] < 10 || !sawLogger[0]) {
            throw new AssertionError("walk java.logging failed: " + walkClasses[0]);
        }

        // Non-existent file
        if (Files.exists(jrt.getPath("/modules/java.base/NoSuchClass.class"))) {
            throw new AssertionError("unexpected existence");
        }

        // Close jrt and URLClassLoader
        jrt.close();
        if (jrt.isOpen()) throw new AssertionError("expected closed");
        boolean threwClosed = false;
        try {
            Files.readAllBytes(objRel);
        } catch (ClosedFileSystemException e) {
            threwClosed = true;
        }
        if (!threwClosed) throw new AssertionError("expected ClosedFileSystemException");
        cl.close();

        // 3. Open jrt:/ via env["java.home"] (2-arg overload)
        Map<String, String> env = new HashMap<>();
        env.put("java.home", jdkHome.toString());
        try (FileSystem jrt2 = FileSystems.newFileSystem(URI.create("jrt:/"), env)) {
            if (!Files.isRegularFile(jrt2.getPath("/modules/java.base/java/lang/String.class"))) {
                throw new AssertionError("String.class missing via env java.home");
            }
        }

        // 4. Open jrt:/ via stripped dir without jmods/ -> must throw cleanly
        if (args.length >= 2) {
            Map<String, String> badEnv = new HashMap<>();
            badEnv.put("java.home", args[1]);
            boolean threwMissing = false;
            try {
                FileSystems.newFileSystem(URI.create("jrt:/"), badEnv).close();
            } catch (FileSystemNotFoundException | java.io.IOException e) {
                threwMissing = e.getMessage() != null && e.getMessage().contains("jmods");
                if (!threwMissing) {
                    throw new AssertionError("expected jmods in message, got: " + e.getMessage());
                }
            }
            if (!threwMissing) throw new AssertionError("expected FileSystemNotFoundException for missing jmods");
        }

        System.out.println("JRT_OK:" + (bytes.length > 0) + ":" + (listCount >= 10) + ":" + (walkClasses[0] >= 10));
    }
}
