import java.io.*;
import java.net.URI;
import java.net.URISyntaxException;
import java.nio.charset.Charset;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.attribute.BasicFileAttributes;
import java.nio.file.attribute.FileTime;
import java.util.*;
import java.util.jar.JarOutputStream;
import java.util.jar.Manifest;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import java.util.zip.ZipInputStream;
import javax.tools.*;
import javax.tools.JavaFileObject.Kind;

import static java.nio.charset.StandardCharsets.UTF_8;
import static javax.tools.StandardLocation.CLASS_PATH;

/**
 * Stock JDK 17 javac harness for mcj-nos pool. Checkpoint with --wait-stdin READY_FILE,
 * or pass --aot instead of READY_FILE to run directly under pool --exec (no checkpoint).
 * For a stateless command, use {@code --oneshot -d out Foo.java} or
 * {@code --aot --cache-jars -- --tool javac -proc:none -d out Foo.java}.
 * Worker flags precede the delimiter; one-shot mode uses the process cwd,
 * CLASSPATH and standard streams directly and never enters the frame loop.
 * See tests/nos/test_javac_aot_pool.sh for native JDK 23 compilation and invocation.
 * Use --cache-jars with an explicit classpath and -proc:none for the in-memory JAR path.
 * --warm-jdk prepares the resident module filesystem and reads release 17 signatures
 * once at direct-worker startup. Use a dedicated pool per JDK and set JAVA_HOME before
 * starting it; change the pool key and restart when the toolchain changes.
 * Each job supplies ordinary javac arguments (including @argfiles). Use trusted
 * inputs only: processors/plugins run with the worker's cwd and environment; we
 * resolve javac paths and CLASSPATH explicitly per request.
 *
 * <p>With optional adapters, prefix a job with {@code --tool javac}, {@code --tool turbine},
 * {@code --tool d8} or {@code --tool fuse-javac-d8}. See McjNosD8Bridge.java and
 * tests/nos/test_pool_fused.sh for compilation, launch and job examples. The adapters
 * are loaded only on demand, after checkpoint. Plain javac needs only this source file.
 */
public final class McjNosToolWorker {
    private static final int MAX_FRAME = 64 << 20;
    private static final Set<String> CACHED_FLAGS = Set.of(new String[]{
            "-proc:none", "-g", "-parameters", "-nowarn", "-Werror", "-Xlint"});
    private final JavaCompiler javac = Objects.requireNonNull(ToolProvider.getSystemJavaCompiler());
    private final JarCache cache;
    private final boolean oneShot;
    private Tool turbine;
    private DexTool dex;

    interface Tool {
        int run(Path cwd, List<String> args, JarCache cache) throws Exception;
    }

    record Fusion(SortedMap<String, byte[]> classes, Path outputJar, Path compliment,
                  boolean excludeR, boolean async) {}

    interface DexTool {
        void run(Path cwd, List<String> args, JarCache cache, Fusion fusion) throws Exception;
    }

    private McjNosToolWorker(long maxBytes, boolean oneShot) {
        cache = new JarCache(maxBytes);
        this.oneShot = oneShot;
    }

    // A package index avoids scanning every entry of every archive for each javac list().
    private static final class Index {
        final Map<String, Map<String, Entry>> packages = new HashMap<>();
        private Map<String, byte[]> entries, descriptors;

        // Turbine also needs manifest metadata and transitive stubs. Cache
        // its flat view separately from javac's release-specific overlays.
        Map<String, byte[]> entries() {
            if (entries == null) {
                var result = new HashMap<String, byte[]>();
                packages.forEach((pkg, files) -> files.forEach((name, e) -> result.put(pkg + name, e.data)));
                entries = Collections.unmodifiableMap(result);
            }
            return entries;
        }

        // Rebuilding every descriptor for android.jar on each tiny edit can
        // cost more than the actual lookup. Evict this index with its archive.
        Map<String, byte[]> descriptors() {
            if (descriptors == null) {
                var result = new HashMap<String, byte[]>();
                packages.forEach((pkg, files) -> {
                    if (pkg.startsWith("META-INF/")) return;
                    files.forEach((name, entry) -> {
                        if (name.endsWith(".class") && !name.equals("module-info.class"))
                            result.put(descriptor(pkg + name), entry.data);
                    });
                });
                descriptors = Collections.unmodifiableMap(result);
            }
            return descriptors;
        }

        void put(String name, Entry entry) {
            int split = name.lastIndexOf('/') + 1;
            packages.computeIfAbsent(name.substring(0, split), k -> new LinkedHashMap<>())
                    .put(name.substring(split), entry);
        }
    }

    static String descriptor(String path) {
        return "L" + path.substring(0, path.length() - Kind.CLASS.extension.length()) + ";";
    }

    private record Entry(byte[] data, long modified) {}
    private record Archive(Index base, NavigableMap<Integer, Index> versions, long size, boolean implicitPath) {
        // Version selection belongs to the job, not to the file's cache key. Share
        // byte arrays and copy only package maps affected by versioned overrides.
        Index view(int release) {
            if (versions.isEmpty() || versions.firstKey() > release) return base;
            var view = new Index();
            view.packages.putAll(base.packages);
            for (var version : versions.entrySet()) {
                if (version.getKey() > release) break;
                version.getValue().packages.forEach((pkg, entries) -> {
                    var merged = new LinkedHashMap<>(view.packages.getOrDefault(pkg, Map.of()));
                    merged.putAll(entries);
                    view.packages.put(pkg, merged);
                });
            }
            return view;
        }

        static Archive read(Path path, long limit) throws IOException {
            var base = new Index();
            var versions = new TreeMap<Integer, Index>();
            boolean multiRelease = false, implicitPath = false;
            long size = 0;
            // Sequential reads handle data descriptors without keeping files open
            // or introducing a virtual ZipFile.getInputStream edge to JarVerifier.
            // Check the central directory too: ZipInputStream alone accepts
            // missing/truncated archives as an empty or partial classpath.
            try (var directory = new ZipFile(path.toFile());
                 var zip = new ZipInputStream(new BufferedInputStream(Files.newInputStream(path)))) {
                int count = 0;
                for (ZipEntry item; (item = zip.getNextEntry()) != null;) {
                    count++;
                    if (item.isDirectory()) continue;
                    String name = item.getName();
                    var indexed = directory.getEntry(name);
                    if (indexed == null) return null;
                    long length = indexed.getSize();
                    if (length < 0 || length >= Integer.MAX_VALUE || length > limit - size) return null;
                    byte[] data = new byte[(int) length];
                    if (zip.readNBytes(data, 0, data.length) != data.length || zip.read() != -1)
                        throw new IOException("bad entry: " + name);
                    size += data.length;
                    if (name.equalsIgnoreCase("META-INF/MANIFEST.MF")) {
                        var attrs = new Manifest(new ByteArrayInputStream(data)).getMainAttributes();
                        // Delegate the entire search path to javac for implicit dependencies.
                        implicitPath = attrs.getValue("Class-Path") != null;
                        multiRelease = Boolean.parseBoolean(attrs.getValue("Multi-Release"));
                    }
                    var entry = new Entry(data, item.getTime());
                    base.put(name, entry);
                    String prefix = "META-INF/versions/";
                    if (name.startsWith(prefix)) {
                        int slash = name.indexOf('/', prefix.length());
                        if (slash < 0) continue;
                        String digits = name.substring(prefix.length(), slash);
                        if (digits.isEmpty() || digits.charAt(0) < '1' || digits.charAt(0) > '9') continue;
                        boolean decimal = true;
                        for (int i = 1; i < digits.length(); i++) {
                            if (digits.charAt(i) < '0' || digits.charAt(i) > '9') { decimal = false; break; }
                        }
                        if (!decimal) continue;
                        int version;
                        try { version = Integer.parseInt(digits); }
                        catch (NumberFormatException ignored) { continue; }
                        String logical = name.substring(slash + 1);
                        if (version >= 9 && !logical.startsWith("META-INF/"))
                            versions.computeIfAbsent(version, k -> new Index()).put(logical, entry);
                    }
                }
                if (count != directory.size()) return null;
            }
            if (!multiRelease) versions.clear();
            return new Archive(base, versions, Math.max(size, 1), implicitPath);
        }
    }

    // On Linux fileKey is (st_dev, st_ino); FileTime retains nanoseconds. Do
    // not attach job paths, javac objects, file handles or diagnostics to entries.
    private record Stamp(Object key, FileTime mtime, long size) {}
    static final class JarCache {
        final LinkedHashMap<Stamp, Archive> jars = new LinkedHashMap<>(16, 0.75f, true);
        final long limit;
        long bytes, hits, misses, evictions;

        JarCache(long limit) { this.limit = limit; }

        private Index index(Path path) throws IOException {
            var stat = Files.readAttributes(path, BasicFileAttributes.class);
            if (!stat.isRegularFile()) return null;
            var archive = get(path, stat);
            return archive == null ? null : archive.base;
        }

        Map<String, byte[]> dexClasses(Path path) throws IOException {
            var index = index(path);
            return index == null ? null : index.descriptors();
        }

        Map<String, byte[]> entries(Path path) throws IOException {
            var index = index(path);
            return index == null ? null : index.entries();
        }

        Archive get(Path path, BasicFileAttributes stat) throws IOException {
            Object key = stat.fileKey() != null ? stat.fileKey() : path.toRealPath();
            var stamp = new Stamp(key, stat.lastModifiedTime(), stat.size());
            var archive = jars.get(stamp);
            if (archive != null) {
                hits++;
                return archive;
            }
            misses++;
            archive = Archive.read(path, limit);
            if (archive == null) return null;
            var lru = jars.values().iterator();
            while (archive.size > limit - bytes) {
                bytes -= lru.next().size;
                lru.remove();
                evictions++;
            }
            jars.put(stamp, archive);
            bytes += archive.size;
            return archive;
        }
    }

    private static Kind kind(String name) {
        if (name.endsWith(".class")) return Kind.CLASS;
        if (name.endsWith(".java")) return Kind.SOURCE;
        if (name.endsWith(".html")) return Kind.HTML;
        return Kind.OTHER;
    }

    private static final class JarInput extends SimpleJavaFileObject {
        final String name;
        final Entry entry;
        final Charset charset;

        JarInput(Path jar, String name, Entry entry, Charset charset) {
            super(uri(jar, name), kind(name));
            this.name = name;
            this.entry = entry;
            this.charset = charset;
        }

        private static URI uri(Path jar, String name) {
            try { return new URI("archive", jar + "!/" + name, null); }
            catch (URISyntaxException e) { throw new IllegalArgumentException(e); }
        }

        @Override public InputStream openInputStream() { return new ByteArrayInputStream(entry.data); }
        @Override public long getLastModified() { return entry.modified; }
        @Override public CharSequence getCharContent(boolean ignoreErrors) throws IOException {
            if (ignoreErrors) return new String(entry.data, charset);
            return charset.newDecoder().decode(java.nio.ByteBuffer.wrap(entry.data));
        }
    }

    // Intercept CLASS_PATH before javac's SearchPath would open/examine each
    // archive. Only directories are given to the delegate, always fresh per job.
    private record Root(int position, Path path, Index index) implements JavaFileManager.Location {
        @Override public String getName() { return path.toString(); }
        @Override public boolean isOutputLocation() { return false; }
    }
    private static final class ClassPath extends ForwardingJavaFileManager<StandardJavaFileManager> {
        // Only index the effective release view. The lists are in classpath
        // order, even when a class is present in several archives.
        private final NavigableMap<String, List<Root>> pkgToRoots = new TreeMap<>();
        private final List<Root> directories = new ArrayList<>();
        private final Charset charset;

        ClassPath(StandardJavaFileManager files, List<Root> roots, Charset charset) throws IOException {
            super(files);
            this.charset = charset;
            // Give each directory a location so javac handles symlinks, relative
            // paths and recursive listings without changing classpath order.
            var dirs = new ArrayList<Path>();
            for (Root root : roots) {
                if (root.index != null) {
                    for (String pkg : root.index.packages.keySet())
                        pkgToRoots.computeIfAbsent(pkg, k -> new ArrayList<>()).add(root);
                    continue;
                }
                directories.add(root);
                files.setLocationFromPaths(root, List.of(root.path));
                dirs.add(root.path);
            }
            files.setLocationFromPaths(CLASS_PATH, dirs);
        }

        @Override public boolean hasLocation(Location l) { return l == CLASS_PATH || super.hasLocation(l); }
        @Override public boolean contains(Location l, FileObject file) throws IOException {
            return file instanceof JarInput ? l == CLASS_PATH : super.contains(l, file);
        }
        @Override public boolean isSameFile(FileObject a, FileObject b) {
            if (a instanceof JarInput x && b instanceof JarInput y) return x.toUri().equals(y.toUri());
            if (a instanceof JarInput || b instanceof JarInput) return false;
            return super.isSameFile(a, b);
        }
        @Override public String inferBinaryName(Location l, JavaFileObject file) {
            if (file instanceof JarInput f)
                return f.name.substring(0, f.name.length() - f.getKind().extension.length()).replace('/', '.');
            return super.inferBinaryName(l, file);
        }

        private static String prefix(String pkg) { return pkg.isEmpty() ? "" : pkg.replace('.', '/') + "/"; }

        // Directory contents can change during a job (generated sources).
        // Keep them live instead of walking arbitrary directory trees. Merge
        // just those roots with the indexed hits, never unrelated archives.
        private List<Root> candidates(String pkg) {
            List<Root> jars = pkgToRoots.get(pkg);
            if (jars == null) return directories;
            if (directories.isEmpty()) return jars;
            var ordered = new ArrayList<Root>(directories.size() + jars.size());
            int d = 0;
            for (var jar : jars) {
                while (d < directories.size() && directories.get(d).position < jar.position)
                    ordered.add(directories.get(d++));
                ordered.add(jar);
            }
            while (d < directories.size()) ordered.add(directories.get(d++));
            return ordered;
        }

        private JarInput lookup(Root root, String name) {
            int split = name.lastIndexOf('/') + 1;
            var pkg = root.index.packages.get(name.substring(0, split));
            Entry entry = pkg == null ? null : pkg.get(name.substring(split));
            return entry == null ? null : new JarInput(root.path, name, entry, charset);
        }

        @Override public JavaFileObject getJavaFileForInput(Location l, String name, Kind kind) throws IOException {
            if (l != CLASS_PATH) return super.getJavaFileForInput(l, name, kind);
            String path = name.replace('.', '/') + kind.extension;
            for (Root root : candidates(path.substring(0, path.lastIndexOf('/') + 1))) {
                var file = root.index == null ? fileManager.getJavaFileForInput(root, name, kind) : lookup(root, path);
                if (file != null) return file;
            }
            return null;
        }
        @Override public FileObject getFileForInput(Location l, String pkg, String name) throws IOException {
            if (l != CLASS_PATH) return super.getFileForInput(l, pkg, name);
            String path = prefix(pkg) + name;
            for (Root root : candidates(path.substring(0, path.lastIndexOf('/') + 1))) {
                var file = root.index == null ? fileManager.getFileForInput(root, pkg, name) : lookup(root, path);
                if (file != null) return file;
            }
            return null;
        }

        @Override public Iterable<JavaFileObject> list(Location l, String pkg, Set<Kind> kinds, boolean recurse)
                throws IOException {
            if (l != CLASS_PATH) return super.list(l, pkg, kinds, recurse);
            String prefix = prefix(pkg);
            var result = new ArrayList<JavaFileObject>();
            if (!recurse) {
                for (Root root : candidates(prefix)) {
                    if (root.index == null) fileManager.list(root, pkg, kinds, false).forEach(result::add);
                    else listPackage(root, prefix, kinds, result);
                }
            } else {
                // Gather matching packages only, then emit root-major so
                // shadowing is identical for recursive and exact lookups.
                var matches = new TreeMap<Root, List<String>>(Comparator.comparingInt(Root::position));
                for (Root dir : directories) matches.put(dir, List.of());
                for (var entry : pkgToRoots.tailMap(prefix).entrySet()) {
                    String sub = entry.getKey();
                    if (!sub.startsWith(prefix)) break;
                    if (sub.startsWith("META-INF/")) continue;
                    for (Root root : entry.getValue())
                        matches.computeIfAbsent(root, k -> new ArrayList<>()).add(sub);
                }
                for (var item : matches.entrySet()) {
                    Root root = item.getKey();
                    if (root.index == null) fileManager.list(root, pkg, kinds, true).forEach(result::add);
                    else for (String sub : item.getValue()) listPackage(root, sub, kinds, result);
                }
            }
            return result;
        }

        private void listPackage(Root root, String pkg, Set<Kind> kinds, List<JavaFileObject> result) {
            var entries = root.index.packages.get(pkg);
            if (entries != null) entries.forEach((name, entry) -> {
                if (kinds.contains(kind(name))) result.add(new JarInput(root.path, pkg + name, entry, charset));
            });
        }
    }

    private List<Root> openJars(List<Path> paths, int release) throws IOException {
        List<Root> roots = new ArrayList<>();
        for (Path path : paths) {
            var stat = Files.readAttributes(path, BasicFileAttributes.class);
            if (stat.isDirectory()) {
                roots.add(new Root(roots.size(), path, null));
            } else if (stat.isRegularFile() && path.toString().endsWith(".jar")) {
                var archive = cache.get(path, stat);
                if (archive == null || archive.implicitPath) return null;
                roots.add(new Root(roots.size(), path, archive.view(release)));
            } else return null;
        }
        return roots;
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

    // javac command files: '#' starts a comment only between tokens. Backslash
    // escapes (including line continuation) are interpreted only inside quotes.
    private static List<String> tokenize(String text) {
        var tokens = new ArrayList<String>();
        String whitespace = " \t\f\r\n";
        int i = 0;
        while (i < text.length()) {
            if (whitespace.indexOf(text.charAt(i)) >= 0) { i++; continue; }
            if (text.charAt(i) == '#') {
                while (i < text.length() && "\r\n".indexOf(text.charAt(i)) < 0) i++;
                continue;
            }
            var token = new StringBuilder();
            char quote = 0;
            while (i < text.length()) {
                char c = text.charAt(i++);
                if (c == '\r' || c == '\n' || (quote == 0 && whitespace.indexOf(c) >= 0)) break;
                if (quote == 0 && (c == '\'' || c == '"')) { quote = c; continue; }
                if (quote != 0 && c == quote) { quote = 0; continue; }
                if (quote != 0 && c == '\\' && i < text.length()) {
                    c = text.charAt(i++);
                    if (c == '\r' || c == '\n') {
                        while (i < text.length() && whitespace.indexOf(text.charAt(i)) >= 0) i++;
                        continue;
                    }
                    c = switch (c) {
                        case 'n' -> '\n'; case 't' -> '\t'; case 'r' -> '\r'; case 'f' -> '\f'; default -> c;
                    };
                }
                token.append(c);
            }
            tokens.add(token.toString());
        }
        return tokens;
    }

    private static void expand(Path cwd, List<String> args, Set<Path> active, List<String> result) throws IOException {
        for (String arg : args) {
            if (arg.startsWith("-J")) continue; // VM launcher flags do not apply to an already running JVM.
            if (arg.startsWith("@@")) result.add(arg.substring(1));
            else if (arg.startsWith("@") && arg.length() > 1) {
                Path file = cwd.resolve(arg.substring(1)).toRealPath();
                if (active.size() >= 32) throw new IOException("argfile depth exceeded: " + file);
                if (!active.add(file)) throw new IOException("argfile cycle: " + file);
                expand(cwd, tokenize(Files.readString(file, UTF_8)), active, result);
                active.remove(file);
            } else result.add(arg);
        }
    }

    static List<String> expand(Path cwd, List<String> args) throws IOException {
        var expanded = new ArrayList<String>();
        expand(cwd, args, new HashSet<>(), expanded);
        return expanded;
    }

    private static final class MemoryOutput extends ForwardingJavaFileManager<JavaFileManager> {
        final Map<String, byte[]> classes;

        MemoryOutput(JavaFileManager files, Map<String, byte[]> classes) {
            super(files);
            this.classes = classes;
        }

        @Override public JavaFileObject getJavaFileForOutput(Location location, String name, Kind kind,
                                                              FileObject sibling) throws IOException {
            if (location != StandardLocation.CLASS_OUTPUT || kind != Kind.CLASS)
                throw new IOException("fused jobs require ordinary non-module class output");
            String path = name.replace('.', '/') + kind.extension;
            return new SimpleJavaFileObject(URI.create("mem:///" + path), kind) {
                @Override public OutputStream openOutputStream() {
                    return new ByteArrayOutputStream() {
                        @Override public void close() { classes.put(path, toByteArray()); }
                    };
                }
            };
        }
    }

    // A directory without services is just a classpath root. Reject even a
    // dangling services link and don't mistake an I/O error for absence.
    private static boolean plainDirectory(Path path) throws IOException {
        if (!Files.isDirectory(path)) return false;
        Path services = path.resolve("META-INF/services");
        if (Files.isSymbolicLink(services)) return false;
        try {
            Files.readAttributes(services, BasicFileAttributes.class);
            return false;
        } catch (java.nio.file.NoSuchFileException absent) {
            return true;
        }
    }

    private int compile(Path cwd, String cp, List<String> args, boolean cached,
                        Map<String, byte[]> output) throws IOException {
        List<String> cli = new ArrayList<>();
        List<String> options = new ArrayList<>();
        List<Path> sources = new ArrayList<>();
        int release = Runtime.version().feature();
        Charset charset = Charset.defaultCharset();
        String processorPath = null;
        if (output != null && cp == null) cp = ".";
        for (var it = args.iterator(); it.hasNext();) {
            String arg = it.next();
            int split = arg.startsWith("--") ? arg.indexOf('=') : -1;
            String name = split < 0 ? arg : arg.substring(0, split);
            if (!arg.startsWith("-") && arg.endsWith(".java")) {
                Path source = cwd.resolve(arg);
                cli.add(source.toString());
                sources.add(source);
                if (!Files.isRegularFile(source) || source.endsWith("module-info.java")) cached = false;
                continue;
            }
            switch (name) {
                case "-cp", "-classpath", "--class-path" -> cp = split < 0 ? it.next() : arg.substring(split + 1);
                case "-d", "-s", "-h", "-Xstdout", "--system", "--source-path", "-sourcepath",
                     "-p", "--module-path", "--upgrade-module-path", "--module-source-path",
                     "--processor-path", "-processorpath", "--processor-module-path", "--patch-module",
                     "--boot-class-path", "-bootclasspath", "-extdirs", "-endorseddirs",
                     "--release", "-encoding", "--add-exports" -> {
                    String value = split < 0 ? it.next() : arg.substring(split + 1);
                    switch (name) {
                        case "--release" -> release = Integer.parseInt(value);
                        case "-encoding" -> charset = Charset.forName(value);
                        case "--add-exports" -> { }
                        case "-d" -> {
                            if (output != null) continue; // Replaced by --javac-out.
                            value = cwd.resolve(value).toString();
                        }
                        case "--source-path", "-sourcepath" -> {
                            if (!value.isEmpty()) value = pathList(cwd, value);
                        }
                        case "--processor-path", "-processorpath" -> {
                            value = resolveOption(cwd, name, value);
                            processorPath = value;
                        }
                        default -> {
                            value = resolveOption(cwd, name, value);
                            cached = false;
                        }
                    }
                    cli.add(name);
                    cli.add(value);
                    options.add(name);
                    options.add(value);
                }
                default -> {
                    cli.add(arg);
                    options.add(arg);
                    if (!CACHED_FLAGS.contains(arg)
                            && !arg.startsWith("-g:") && !arg.startsWith("-Xlint:") && !arg.startsWith("-XD")
                            && !arg.startsWith("-Xplugin:") && !arg.startsWith("--should-stop="))
                        cached = false;
                }
            }
        }
        if (output != null && (!options.contains("-proc:none") || sources.isEmpty()))
            throw new IOException("fused javac requires -proc:none and Java source files");
        List<Root> roots = null;
        if (cached && cp != null && !sources.isEmpty() && (options.contains("-proc:none") || processorPath != null)) {
            try {
                roots = openJars(paths(cwd, cp), release);
            } catch (IOException e) {
                roots = null; // Missing or malformed jar: use javac's ordinary CLI diagnostics.
            }
        }
        // Validate -processorpath before javac opens --release's ct.sym: in JDK 23,
        // JavacTaskImpl.prepareCompiler runs initPlugins() before assigning compiler,
        // so an unsealed-plugin exception there skips compiler.close() and leaks ct.sym.
        if (processorPath != null) {
            List<java.net.URL> urls = new ArrayList<>();
            var entries = paths(cwd, processorPath);
            for (Path p : entries) urls.add(p.toUri().toURL());
            var probe = new java.net.URLClassLoader(urls.toArray(java.net.URL[]::new), null);
            try (probe) {
                probe.loadClass("java.lang.Object");
            } catch (ClassNotFoundException e) {
                String msg = e.getMessage();
                if (msg != null && (msg.contains("seal-plugins") || msg.contains("Unsealed")
                        || msg.contains("not baked"))) {
                    throw new ServiceConfigurationError(msg, e);
                }
                // A plain AOT binary has no registry. Its URLClassLoader cannot
                // resolve even Object, so don't silently ignore plugin inputs.
                if (oneShot) {
                    for (Path entry : entries) {
                        if (!plainDirectory(entry)) throw new ServiceConfigurationError(
                                "Unsealed processor path: " + entry + "; rebuild with --seal-plugins <jar>", e);
                    }
                }
            }
        }
        if (roots != null || output != null) {
            try (var files = javac.getStandardFileManager(null, null, charset)) {
                JavaFileManager manager = files;
                if (roots != null) manager = new ClassPath(files, roots, charset);
                else options.addAll(List.of("-classpath", pathList(cwd, cp)));
                if (output != null) manager = new MemoryOutput(manager, output);
                var units = files.getJavaFileObjectsFromPaths(sources);
                var diagnostics = new PrintWriter(new OutputStreamWriter(System.err, UTF_8), true);
                try {
                    return javac.getTask(diagnostics, manager, null, options, null, units).call() ? 0 : 1;
                } finally {
                    diagnostics.flush();
                }
            }
        }
        if (cp != null) {
            cli.add("-classpath");
            cli.add(pathList(cwd, cp));
        }
        // javac.run expands command files itself. Preserve any escaped literal '@'.
        cli.replaceAll(s -> s.startsWith("@") ? "@" + s : s);
        return javac.run(new ByteArrayInputStream(new byte[0]), System.out, System.err, cli.toArray(String[]::new));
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

    // Avoid marker files or writes in a build action's directory. Keep jrt's
    // default module index hot but close each job's release-specific filesystem.
    private void warmJdk() throws IOException {
        var source = new SimpleJavaFileObject(URI.create("mem:///Warm.java"), Kind.SOURCE) {
            @Override public CharSequence getCharContent(boolean ignoreErrors) {
                return "class Warm { String text; }";
            }
        };
        for (boolean release : new boolean[]{false, true}) {
            try (var files = javac.getStandardFileManager(null, null, UTF_8)) {
                files.setLocationFromPaths(CLASS_PATH, List.of());
                var sink = new MemoryOutput(files, new HashMap<>());
                var opts = release ? List.of("-proc:none", "--release", "17") : List.of("-proc:none");
                if (!javac.getTask(null, sink, null, opts, null, List.of(source)).call())
                    throw new IOException("javac boot classpath warmup failed");
            }
        }
    }

    private void warmup(Path ready) throws IOException {
        var dir = Files.createTempDirectory(ready.getParent(), "javac-");
        try {
            Files.writeString(dir.resolve("Warm.java"), "class Warm { String f(int x) { return \"x=\" + x; } }");
            new JarOutputStream(Files.newOutputStream(dir.resolve("empty.jar"))).close();
            for (int i = 0; i < 6; i++) {
                var args = new ArrayList<>(List.of("-proc:none", "-d", ".", "Warm.java"));
                if (i % 3 != 0) args.addAll(List.of("--release", i % 3 == 1 ? "11" : "17"));
                if (compile(dir, "empty.jar", args, i >= 3, null) != 0)
                    throw new IOException("javac warmup failed");
            }
        } finally {
            Files.deleteIfExists(dir.resolve("Warm.class"));
            Files.deleteIfExists(dir.resolve("Warm.java"));
            Files.deleteIfExists(dir.resolve("empty.jar"));
            Files.delete(dir);
        }
    }

    private static String string(DataInputStream in) throws IOException {
        int n = in.readInt();
        if (n < 0 || n > in.available()) throw new IOException("bad string length");
        byte[] data = new byte[n];
        in.readFully(data);
        return new String(data, UTF_8);
    }

    private int fuse(Path cwd, String cp, List<String> args, JarCache jobCache) throws Exception {
        Path output = null, compliment = null;
        boolean excludeR = false, async = false;
        int start = args.indexOf("--javac"), end = args.indexOf("--d8");
        if (start < 0 || end <= start) throw new IOException("expected --javac ARGS --d8 ARGS");
        for (var it = args.subList(0, start).iterator(); it.hasNext();) {
            String flag = it.next();
            switch (flag) {
                case "--javac-out" -> output = cwd.resolve(it.next());
                case "--compliment-jar" -> compliment = cwd.resolve(it.next());
                case "--exclude-r" -> excludeR = true;
                case "--async-javac-jar" -> async = true;
                default -> throw new IOException("unknown fused option: " + flag);
            }
        }
        if (output == null && async) throw new IOException("--async-javac-jar requires --javac-out");
        var classes = new TreeMap<String, byte[]>();
        int status = compile(cwd, cp, expand(cwd, args.subList(start + 1, end)), jobCache != null, classes);
        if (status != 0) return status;
        var fusion = new Fusion(classes, output, compliment, excludeR, async);
        dex.run(cwd, args.subList(end + 1, args.size()), jobCache, fusion);
        return 0;
    }

    private int job(byte[] frame, boolean cached) throws Exception {
        var in = new DataInputStream(new ByteArrayInputStream(frame));
        Path cwd = Path.of(string(in));
        if (!cwd.isAbsolute() || !Files.isDirectory(cwd)) throw new IOException("invalid cwd");
        int count = in.readInt();
        if (count < 0 || count > in.available() / 4) throw new IOException("bad env count");
        String cp = null;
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
        return dispatch(cwd, cp, args, cached);
    }

    private int dispatch(Path cwd, String cp, List<String> args, boolean cached) throws Exception {
        String tool = "javac";
        if (!args.isEmpty() && args.get(0).equals("--tool")) {
            if (args.size() < 2) throw new IOException("missing --tool name");
            tool = args.get(1);
            args = args.subList(2, args.size());
        }
        JarCache jobCache = cached ? cache : null;
        switch (tool) {
            case "javac" -> { return compile(cwd, cp, expand(cwd, args), cached, null); }
            case "turbine" -> {
                if (turbine == null) turbine = (Tool) Class.forName("McjNosMultiWorker").getConstructor().newInstance();
                // Without --cache-jars keep the archive view only for this request.
                // Turbine's ordinary lazy bindings otherwise keep input FDs open.
                return turbine.run(cwd, args, cached ? cache : new JarCache(cache.limit));
            }
            case "d8", "fuse-javac-d8" -> {
                if (dex == null) dex = (DexTool) Class.forName("McjNosD8Bridge").getConstructor().newInstance();
                if (tool.equals("fuse-javac-d8")) return fuse(cwd, cp, args, jobCache);
                dex.run(cwd, args, jobCache, null);
                return 0;
            }
            default -> throw new IOException("unknown tool: " + tool);
        }
    }

    private static int failure(Throwable e) {
        if (e instanceof ClassNotFoundException || e instanceof LinkageError || e instanceof ServiceConfigurationError) {
            System.err.println("worker: missing or incompatible tool adapter or JAR: " + e);
        } else if (e instanceof java.lang.reflect.InvocationTargetException && e.getCause() != null) {
            System.err.println("worker: " + e + ": " + e.getCause());
        } else {
            System.err.println("worker: " + e);
        }
        return 2;
    }

    private String cacheStats() {
        return "CACHE hits=" + cache.hits + " misses=" + cache.misses
                + " evictions=" + cache.evictions + " bytes=" + cache.bytes + "\n";
    }

    private int oneShot(List<String> args, boolean cached, boolean stats) {
        try {
            return dispatch(Path.of(".").toAbsolutePath().normalize(), System.getenv("CLASSPATH"), args, cached);
        } catch (Exception | LinkageError | ServiceConfigurationError e) {
            return failure(e);
        } finally {
            if (stats) System.err.print(cacheStats());
            System.out.flush();
            System.err.flush();
        }
    }

    // Keep capturing both streams as bytes (including NUL), but do not buffer
    // unbounded compiler or processor output just to reject an oversize response.
    private static final class Capture extends ByteArrayOutputStream {
        synchronized boolean needsNewline() { return count > 0 && buf[count - 1] != '\n'; }
        @Override public synchronized void write(int b) {
            if (count < MAX_FRAME) super.write(b);
        }
        @Override public synchronized void write(byte[] b, int off, int len) {
            super.write(b, off, Math.min(len, MAX_FRAME - count));
        }
    }

    private void serve(boolean cached, boolean stats, boolean autoTrim) throws IOException {
        var stdin = System.in;
        var stdout = System.out;
        var stderr = System.err;
        try {
            serveFrames(new DataInputStream(stdin), new DataOutputStream(stdout), cached, stats, autoTrim);
        } finally {
            System.setIn(stdin);
            System.setOut(stdout);
            System.setErr(stderr);
        }
    }

    private void serveFrames(DataInputStream in, DataOutputStream wire,
                             boolean cached, boolean stats, boolean autoTrim) throws IOException {
        // Keep the stream identities stable: javac's file manager may retain a diagnostic writer.
        var out = new Capture();
        var err = new Capture();
        System.setIn(new ByteArrayInputStream(new byte[0]));
        System.setOut(new PrintStream(out, true, UTF_8));
        System.setErr(new PrintStream(err, true, UTF_8));
        Runtime rt = autoTrim ? Runtime.getRuntime() : null;
        long trimThresh = 0L;
        long prevTot = 0L;
        int jobsSinceTrim = 0;
        if (rt != null) {
            long cacheBudget = cached ? Math.min(cache.limit, 1L << 30) * 2L : 0L;
            long want = Math.max(256L << 20, cacheBudget);
            trimThresh = Math.min(want, rt.maxMemory());
            prevTot = rt.totalMemory();
        }
        // Network byte order; length excludes itself. Only EOF between frames is clean.
        int first;
        while ((first = in.read()) != -1) {
            long jobT0 = autoTrim ? System.nanoTime() : 0L;
            int size = (first << 24) | (in.readUnsignedByte() << 16) | in.readUnsignedShort();
            if (size < 0 || size > MAX_FRAME) throw new IOException("bad request length");
            byte[] frame = new byte[size];
            in.readFully(frame);
            out.reset();
            err.reset();
            int status;
            try {
                status = job(frame, cached);
            } catch (Exception | LinkageError | ServiceConfigurationError e) {
                status = failure(e);
            }
            System.out.flush();
            System.err.flush();
            String trailer = stats ? cacheStats() : "";
            boolean newline = stats && err.needsNewline();
            if ((long) out.size() + err.size() + trailer.length() + (newline ? 1 : 0) > MAX_FRAME - 8) {
                out.reset();
                err.reset();
                System.err.println("worker: response exceeds 64 MiB");
                status = 3;
                newline = false;
            }
            if (stats) {
                if (newline) System.err.println();
                System.err.print(trailer);
                System.err.flush();
            }
            wire.writeInt(8 + out.size() + err.size());
            wire.writeInt(status);
            wire.writeInt(out.size());
            out.writeTo(wire);
            err.writeTo(wire);
            wire.flush();
            if (rt != null) {
                frame = null;
                long curTot = rt.totalMemory();
                long jobNs = System.nanoTime() - jobT0;
                jobsSinceTrim++;
                if (curTot > trimThresh
                        && (jobNs >= 150_000_000L
                            || curTot > prevTot + (64L << 20)
                            || (jobsSinceTrim >= 16 && rt.freeMemory() > (64L << 20)))) {
                    System.gc();
                    curTot = rt.totalMemory();
                    jobsSinceTrim = 0;
                }
                prevTot = curTot;
            }
        }
    }

    public static void main(String[] args) throws IOException {
        boolean cached = false, stats = false, warm = false;
        long maxMb = 512;
        String usage = "usage: McjNosToolWorker (READY_FILE | --aot [--warm-jdk] | --oneshot) "
                + "[--cache-jars] [--cache-max-mb N] [--cache-stats] [--mode TOOL] [--oneshot] [--] [ARGS...]";
        if (args.length == 0) throw new IllegalArgumentException(usage);
        boolean direct = args[0].equals("--aot") || args[0].equals("--oneshot") || args[0].equals("--");
        boolean once = false;
        String mode = null;
        int i = direct ? 0 : 1;
        options: for (; i < args.length; i++) {
            switch (args[i]) {
                case "--aot" -> {
                    if (i != 0) throw new IllegalArgumentException(usage);
                }
                case "--oneshot" -> {
                    if (!direct || once) throw new IllegalArgumentException(usage);
                    once = true;
                }
                case "--" -> {
                    if (!direct) throw new IllegalArgumentException(usage);
                    once = true;
                    i++;
                    break options;
                }
                case "--mode" -> {
                    if (!direct || mode != null || ++i >= args.length) throw new IllegalArgumentException(usage);
                    mode = args[i];
                }
                case "--warm-jdk" -> {
                    if (!direct) throw new IllegalArgumentException(usage);
                    warm = true;
                }
                case "--cache-jars" -> cached = true;
                case "--cache-stats" -> stats = true;
                case "--cache-max-mb" -> {
                    if (++i >= args.length || (maxMb = Long.parseLong(args[i])) <= 0)
                        throw new IllegalArgumentException(usage);
                }
                default -> {
                    if (!once) throw new IllegalArgumentException(usage);
                    break options;
                }
            }
        }
        if (mode != null && !once) throw new IllegalArgumentException(usage);
        long limit = Math.multiplyExact(maxMb, 1L << 20);
        if (direct) {
            var worker = new McjNosToolWorker(limit, once);
            if (warm) worker.warmJdk();
            if (once) {
                var toolArgs = new ArrayList<String>();
                if (mode != null) toolArgs.addAll(List.of("--tool", mode));
                for (; i < args.length; i++) toolArgs.add(args[i]);
                System.exit(worker.oneShot(toolArgs, cached, stats));
                return;
            }
            worker.serve(cached, stats, true);
            return;
        }
        var marker = Path.of(args[0]).toAbsolutePath();
        new McjNosToolWorker(limit, false).warmup(marker);
        var worker = new McjNosToolWorker(limit, false);
        System.gc();
        Files.createFile(marker);
        worker.serve(cached, stats, false);
    }
}
