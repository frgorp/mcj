import java.io.*;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.attribute.BasicFileAttributes;
import java.nio.file.attribute.FileTime;
import java.util.*;
import java.util.jar.Attributes;
import java.util.jar.JarFile;
import java.util.jar.JarOutputStream;
import javax.tools.JavaCompiler;
import javax.tools.StandardJavaFileManager;
import javax.tools.StandardLocation;
import javax.tools.ToolProvider;

import static java.nio.charset.StandardCharsets.UTF_8;

/**
 * Stock JDK 17 javac harness for mcj-nos pool. Checkpoint with --wait-stdin READY_FILE.
 * Each job supplies ordinary javac arguments, not a launcher or an @argfile. Use trusted
 * inputs only: processors/plugins run in this JVM. Their process cwd and environment are
 * those of the snapshot; we resolve javac paths and CLASSPATH explicitly per request.
 */
public final class McjNosToolWorker implements Closeable {
    private static final int MAX_FRAME = 64 << 20;
    private final JavaCompiler javac = Objects.requireNonNull(ToolProvider.getSystemJavaCompiler());
    private StandardJavaFileManager jars;
    private List<Stamp> stamps;

    // On Linux the JDK file key is (st_dev, st_ino); FileTime retains nanoseconds.
    private record Stamp(Path path, Object key, FileTime mtime, long size) {}

    @Override public void close() throws IOException {
        if (jars != null) {
            StandardJavaFileManager old = jars;
            jars = null;
            stamps = null;
            old.close();
        }
    }

    // One ordered, read-only classpath per worker. No directory indexes or implicit
    // manifest dependencies: all retained archives must be restatted before each reuse.
    private boolean openJars(List<Path> paths) throws IOException {
        List<Stamp> next = new ArrayList<>();
        for (Path p : paths) {
            if (!p.toString().endsWith(".jar")) return false;
            var stat = Files.readAttributes(p, BasicFileAttributes.class);
            if (!stat.isRegularFile() || stat.fileKey() == null) return false;
            next.add(new Stamp(p, stat.fileKey(), stat.lastModifiedTime(), stat.size()));
        }
        if (jars != null && next.equals(stamps)) return true;
        close();
        for (Path p : paths) {
            try (var jar = new JarFile(p.toFile(), false)) {
                var manifest = jar.getManifest();
                if (manifest != null && manifest.getMainAttributes().containsKey(Attributes.Name.CLASS_PATH))
                    return false;
            }
        }
        jars = javac.getStandardFileManager(null, null, null);
        jars.setLocationFromPaths(StandardLocation.CLASS_PATH, paths);
        stamps = next;
        return true;
    }

    private static List<Path> paths(Path cwd, String value) {
        List<Path> result = new ArrayList<>();
        for (String entry : value.split(File.pathSeparator, -1)) result.add(cwd.resolve(entry));
        return result;
    }

    private static String pathList(Path cwd, String value) {
        var result = new StringJoiner(File.pathSeparator);
        for (Path p : paths(cwd, value)) result.add(p.toString());
        return result.toString();
    }

    private int compile(Path cwd, String cp, List<String> args, boolean cache) throws IOException {
        List<String> cli = new ArrayList<>();
        List<String> options = new ArrayList<>();
        List<Path> sources = new ArrayList<>();
        Path output = null;
        for (var it = args.iterator(); it.hasNext();) {
            String arg = it.next();
            if (arg.startsWith("@")) throw new IllegalArgumentException("expand javac argfiles before submission");
            if (arg.startsWith("--") && arg.contains("=")) {
                int split = arg.indexOf('=');
                String name = arg.substring(0, split);
                if (name.equals("--class-path")) {
                    cp = arg.substring(split + 1);
                    continue;
                }
                if (name.endsWith("-path") || name.equals("--system") || name.equals("--patch-module")) {
                    cli.add(name);
                    arg = arg.substring(split + 1);
                    cli.add(resolveOption(cwd, name, arg));
                    cache = false;
                    continue;
                }
            }
            switch (arg) {
                case "-cp", "-classpath", "--class-path" -> cp = it.next();
                case "-d" -> {
                    output = cwd.resolve(it.next());
                    cli.add(arg);
                    cli.add(output.toString());
                }
                case "-s", "-h", "-Xstdout", "--system", "--source-path", "-sourcepath",
                     "-p", "--module-path", "--upgrade-module-path", "--module-source-path",
                     "--processor-path", "-processorpath", "--processor-module-path", "--patch-module",
                     "--boot-class-path", "-bootclasspath", "-extdirs", "-endorseddirs" -> {
                    cli.add(arg);
                    cli.add(resolveOption(cwd, arg, it.next()));
                    cache = false;
                }
                case "-proc:none", "-g", "-g:none", "-parameters", "-nowarn", "-Werror" -> {
                    cli.add(arg);
                    options.add(arg);
                }
                default -> {
                    if (!arg.startsWith("-") && arg.endsWith(".java")) {
                        Path source = cwd.resolve(arg);
                        cli.add(source.toString());
                        sources.add(source);
                        if (!Files.isRegularFile(source) || source.endsWith("module-info.java")) cache = false;
                    } else {
                        cli.add(arg);
                        cache = false;
                    }
                }
            }
        }
        if (cache && !sources.isEmpty() && options.contains("-proc:none")) {
            try {
                cache = openJars(paths(cwd, cp));
            } catch (IOException e) {
                cache = false; // Missing or malformed jar: use javac's ordinary CLI diagnostics.
            }
            if (cache) {
                // Never reuse source metadata. Reset the output location even if -d is omitted,
                // resolving symlinks anew rather than relying on javac's canonical path cache.
                try (var inputs = javac.getStandardFileManager(null, null, null)) {
                    if (output == null) jars.setLocation(StandardLocation.CLASS_OUTPUT, null);
                    else jars.setLocationFromPaths(StandardLocation.CLASS_OUTPUT,
                            List.of(Files.createDirectories(output).toRealPath()));
                    var units = inputs.getJavaFileObjectsFromPaths(sources);
                    var diagnostics = new PrintWriter(System.err, true, UTF_8);
                    var task = javac.getTask(diagnostics, jars, null, options, null, units);
                    boolean ok;
                    try { ok = task.call(); }
                    finally { diagnostics.flush(); }
                    if (ok) return 0;
                    close();
                    return 1;
                }
            }
        }
        close();
        cli.add("-classpath");
        cli.add(pathList(cwd, cp));
        return javac.run(InputStream.nullInputStream(), System.out, System.err, cli.toArray(String[]::new));
    }

    private static String resolveOption(Path cwd, String name, String value) {
        return switch (name) {
            case "-s", "-h", "-Xstdout" -> cwd.resolve(value).toString();
            case "--system" -> value.equals("none") ? value : cwd.resolve(value).toString();
            case "--patch-module", "--module-source-path" -> {
                int split = value.indexOf('=') + 1;
                yield value.substring(0, split) + pathList(cwd, value.substring(split));
            }
            default -> pathList(cwd, value);
        };
    }

    private void warmup(Path ready) throws IOException {
        var dir = Files.createTempDirectory(ready.getParent(), "javac-");
        try {
            Files.writeString(dir.resolve("Warm.java"), "class Warm { String f(int x) { return \"x=\" + x; } }");
            new JarOutputStream(Files.newOutputStream(dir.resolve("empty.jar"))).close();
            for (int i = 0; i < 6; i++) {
                if (compile(dir, "empty.jar", List.of("-proc:none", "-d", ".", "Warm.java"), i >= 3) != 0)
                    throw new IOException("javac warmup failed");
            }
        } finally {
            close();
            Files.deleteIfExists(dir.resolve("Warm.class"));
            Files.deleteIfExists(dir.resolve("Warm.java"));
            Files.deleteIfExists(dir.resolve("empty.jar"));
            Files.delete(dir);
        }
    }

    private static String string(DataInputStream in) throws IOException {
        int n = in.readInt();
        if (n < 0 || n > in.available()) throw new IOException("bad string length");
        return new String(in.readNBytes(n), UTF_8);
    }

    private int job(byte[] frame, boolean cache) throws IOException {
        var in = new DataInputStream(new ByteArrayInputStream(frame));
        Path cwd = Path.of(string(in));
        if (!cwd.isAbsolute() || !Files.isDirectory(cwd)) throw new IOException("invalid cwd");
        int count = in.readInt();
        if (count < 0 || count > in.available() / 4) throw new IOException("bad env count");
        String cp = ".";
        while (count-- > 0) {
            String pair = string(in);
            if (pair.startsWith("CLASSPATH=")) cp = pair.substring("CLASSPATH=".length());
        }
        List<String> args = new ArrayList<>();
        int start = frame.length - in.available();
        for (int i = start; i < frame.length; i++) {
            if (frame[i] == 0) {
                args.add(new String(frame, start, i - start, UTF_8));
                start = i + 1;
            }
        }
        if (start != frame.length) throw new IOException("unterminated argv");
        return compile(cwd, cp, args, cache);
    }

    // Keep capturing both streams as bytes (including NUL), but do not buffer
    // unbounded compiler or processor output just to reject an oversize response.
    private static final class Capture extends ByteArrayOutputStream {
        @Override public synchronized void write(int b) {
            if (count < MAX_FRAME) super.write(b);
        }
        @Override public synchronized void write(byte[] b, int off, int len) {
            super.write(b, off, Math.min(len, MAX_FRAME - count));
        }
    }

    private void serve(boolean cache) throws IOException {
        var in = new DataInputStream(System.in);
        var wire = new DataOutputStream(System.out);
        // Keep the stream identities stable: javac's file manager may retain a diagnostic writer.
        var out = new Capture();
        var err = new Capture();
        System.setIn(InputStream.nullInputStream());
        System.setOut(new PrintStream(out, true, UTF_8));
        System.setErr(new PrintStream(err, true, UTF_8));
        // Network byte order; length excludes itself. Only EOF between frames is clean.
        int first;
        while ((first = in.read()) != -1) {
            int size = (first << 24) | (in.readUnsignedByte() << 16) | in.readUnsignedShort();
            if (size < 0 || size > MAX_FRAME) throw new IOException("bad request length");
            byte[] frame = new byte[size];
            in.readFully(frame);
            out.reset();
            err.reset();
            int status;
            try {
                status = job(frame, cache);
            } catch (IOException | RuntimeException e) {
                close();
                System.err.println("javac worker: " + e);
                status = 2;
            }
            if ((long) out.size() + err.size() > MAX_FRAME - 8) {
                out.reset();
                err.reset();
                System.err.println("javac worker: response exceeds 64 MiB");
                status = 3;
            }
            wire.writeInt(8 + out.size() + err.size());
            wire.writeInt(status);
            wire.writeInt(out.size());
            out.writeTo(wire);
            err.writeTo(wire);
            wire.flush();
        }
    }

    public static void main(String[] args) throws IOException {
        if (args.length != 1 && !(args.length == 2 && args[1].equals("--cache-jars")))
            throw new IllegalArgumentException("usage: McjNosToolWorker READY_FILE [--cache-jars]");
        try (var worker = new McjNosToolWorker()) {
            var marker = Path.of(args[0]).toAbsolutePath();
            worker.warmup(marker);
            System.gc();
            Files.createFile(marker);
            worker.serve(args.length == 2);
        }
    }
}
