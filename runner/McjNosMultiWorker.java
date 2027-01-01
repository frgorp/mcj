import com.google.common.base.Supplier;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.turbine.binder.Binder;
import com.google.turbine.binder.ClassPath;
import com.google.turbine.binder.ClassPathBinder;
import com.google.turbine.binder.JimageClassBinder;
import com.google.turbine.binder.Processing;
import com.google.turbine.binder.bound.ModuleInfo;
import com.google.turbine.binder.bytecode.BytecodeBinder;
import com.google.turbine.binder.bytecode.BytecodeBoundClass;
import com.google.turbine.binder.env.Env;
import com.google.turbine.binder.lookup.SimpleTopLevelIndex;
import com.google.turbine.binder.lookup.TopLevelIndex;
import com.google.turbine.binder.sym.ClassSymbol;
import com.google.turbine.binder.sym.ModuleSymbol;
import com.google.turbine.deps.Dependencies;
import com.google.turbine.deps.Transitive;
import com.google.turbine.diag.SourceFile;
import com.google.turbine.diag.TurbineError;
import com.google.turbine.lower.Lower;
import com.google.turbine.main.Main;
import com.google.turbine.options.TurbineOptions;
import com.google.turbine.options.TurbineOptionsParser;
import com.google.turbine.parse.Parser;
import com.google.turbine.tree.Tree;
import com.google.turbine.zip.Zip;
import java.io.BufferedOutputStream;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.time.LocalDateTime;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Optional;
import java.util.Set;
import java.util.jar.JarEntry;
import java.util.jar.JarOutputStream;
import java.util.jar.Manifest;
import java.util.zip.CRC32;
import java.util.zip.ZipFile;

/**
 * Optional Turbine adapter for McjNosToolWorker. Use a JDK that can load the Turbine JAR:
 * <pre>
 * "$JAVA_HOME/bin/javac" --release 17 -Xlint:all -Werror -cp "$TURBINE" -d "$classes" \
 *     runner/McjNosToolWorker.java runner/McjNosMultiWorker.java
 * unzip -q "$TURBINE" -d "$classes/turbine"
 * mcj-nos checkpoint "$image" --wait-stdin "$ready" -- "$JAVA_HOME/bin/java" \
 *     -XX:-UsePerfData -XX:+DisableAttachMechanism -XX:+UseParallelGC \
 *     -cp "$classes:$classes/turbine" McjNosToolWorker "$ready" --cache-jars
 * mcj-nos pool start "$image" --daemon
 * mcj-nos pool run "$image" --cwd "$PWD" -- --tool turbine @compile.params
 * </pre>
 * Plain header JAR jobs share the worker's cached class bytes. More complex options and
 * archives delegate to Main.compile with rebased paths, which may also appear as absolute
 * paths in Turbine metadata. Never call Turbine's process-exiting main method.
 */
public final class McjNosMultiWorker implements McjNosToolWorker.Tool {
    // Turbine params have one argument per line. Expand only file references
    // here, so the stock parser handles single quotes and @@ escapes exactly
    // once without resolving nested paths against the supervisor's cwd.
    private static void expandParams(Path cwd, List<String> args, Set<Path> active, List<String> result)
            throws IOException {
        for (String arg : args) {
            String value = arg;
            if (arg.startsWith("'")) {
                if (arg.length() < 2 || arg.indexOf('\'', 1) != arg.length() - 1)
                    throw new IOException("invalid quoted Turbine argument: " + arg);
                value = arg.substring(1, arg.length() - 1);
            }
            if (!value.startsWith("@") || value.startsWith("@@")) {
                result.add(arg);
                continue;
            }
            if (active.size() >= 32) throw new IOException("params depth exceeded: " + value);
            Path file = cwd.resolve(value.substring(1)).toRealPath();
            if (!active.add(file)) throw new IOException("params cycle: " + file);
            expandParams(cwd, Files.readAllLines(file), active, result);
            active.remove(file);
        }
    }

    @Override public int run(Path cwd, List<String> args, McjNosToolWorker.JarCache cache)
            throws Exception {
        try {
            var expanded = new ArrayList<String>();
            expandParams(cwd, args, new HashSet<>(), expanded);
            var builder = TurbineOptions.builder();
            TurbineOptionsParser.parse(builder, expanded);
            var opts = builder.build();
            if (cache == null || !compileHeaders(cwd, opts, cache)) {
                Main.compile(resolve(cwd, builder, opts));
            }
            return 0;
        } catch (TurbineError | IOException | RuntimeException | AssertionError e) {
            System.err.println(e.getMessage() != null ? e.getMessage() : e);
            return 1;
        }
    }

    // Reuse the parsed builder to retain all non-path options, without mutating user.dir.
    private static TurbineOptions resolve(Path cwd, TurbineOptions.Builder b, TurbineOptions opts) {
        b.setSources(paths(cwd, opts.sources()))
                .setSourceJars(paths(cwd, opts.sourceJars()))
                .setClassPath(paths(cwd, opts.classPath()))
                .setBootClassPath(paths(cwd, opts.bootClassPath()))
                .setProcessorPath(paths(cwd, opts.processorPath()))
                .setDirectJars(paths(cwd, opts.directJars()))
                .setDepsArtifacts(paths(cwd, opts.depsArtifacts()));
        opts.output().ifPresent(s -> b.setOutput(cwd.resolve(s).toString()));
        opts.system().ifPresent(s -> b.setSystem(cwd.resolve(s).toString()));
        opts.headerCompilationOutput().ifPresent(s -> b.setHeaderCompilationOutput(cwd.resolve(s).toString()));
        opts.outputDeps().ifPresent(s -> b.setOutputDeps(cwd.resolve(s).toString()));
        opts.outputManifest().ifPresent(s -> b.setOutputManifest(cwd.resolve(s).toString()));
        opts.profile().ifPresent(s -> b.setProfile(cwd.resolve(s).toString()));
        opts.gensrcOutput().ifPresent(s -> b.setGensrcOutput(cwd.resolve(s).toString()));
        opts.resourceOutput().ifPresent(s -> b.setResourceOutput(cwd.resolve(s).toString()));
        return b.build();
    }

    private static ImmutableList<String> paths(Path cwd, Iterable<String> paths) {
        var result = ImmutableList.<String>builder();
        for (String path : paths) result.add(cwd.resolve(path).toString());
        return result.build();
    }

    private static boolean compileHeaders(Path cwd, TurbineOptions opts, McjNosToolWorker.JarCache cache)
            throws IOException {
        var mode = opts.reducedClasspathMode();
        if (mode != TurbineOptions.ReducedClasspathMode.NONE
                && !(mode == TurbineOptions.ReducedClasspathMode.JAVABUILDER_REDUCED
                     && opts.directJars().isEmpty())) return false;
        if (opts.help() || opts.output().isEmpty() || opts.system().isPresent()
                || opts.outputManifest().isPresent() || opts.headerCompilationOutput().isPresent()
                || opts.gensrcOutput().isPresent() || opts.resourceOutput().isPresent()
                || opts.profile().isPresent()
                || !opts.processors().isEmpty() || !opts.processorPath().isEmpty()
                || !opts.builtinProcessors().isEmpty()) return false;

        var release = opts.languageVersion().release();
        ClassPath cp = bind(cwd, opts.classPath(), cache);
        if (cp == null) return false;
        if (release.isEmpty()) {
            var boot = bind(cwd, opts.bootClassPath(), cache);
            return boot != null && emit(cwd, opts, cp, boot);
        }
        // CtSymClassBinder.bind leaves an open channel behind lazy entry
        // suppliers. Own the iterable until binding *and* lowering finish.
        Path path = Path.of(System.getProperty("turbine.ctSymPath",
                Path.of(System.getProperty("java.home"), "lib/ct.sym").toString()));
        try (var signatures = new Zip.ZipIterable(path)) {
            var boot = releasePath(path, signatures, release.getAsInt());
            if (boot == null) throw new IOException("unsupported release: " + release.getAsInt());
            return emit(cwd, opts, cp, boot);
        }
    }

    private static ClassPath releasePath(Path path, Zip.ZipIterable signatures, int release) throws IOException {
        // ct.sym paths are <release codes>/<module>/<binary name>.sig.
        char code = Character.toUpperCase(Character.forDigit(release, 36));
        var classes = new HashMap<ClassSymbol, BytecodeBoundClass>();
        var modules = new HashMap<ModuleSymbol, ModuleInfo>();
        Env<ClassSymbol, BytecodeBoundClass> env = classes::get;
        for (var entry : signatures) {
            String name = entry.name();
            int first = name.indexOf('/');
            if (first < 0 || !name.endsWith(".sig") || name.substring(0, first).indexOf(code) < 0) continue;
            int second = name.indexOf('/', first + 1);
            if (second < 0) continue;
            if (name.endsWith("/module-info.sig")) {
                var info = BytecodeBinder.bindModuleInfo(name, entry);
                modules.put(new ModuleSymbol(info.name()), info);
            } else {
                var symbol = new ClassSymbol(name.substring(second + 1, name.length() - 4));
                classes.putIfAbsent(symbol, new BytecodeBoundClass(symbol, entry, env, path + "!" + name));
            }
        }
        if (classes.isEmpty()) return release == Runtime.version().feature() ? JimageClassBinder.bindDefault() : null;
        return new Classes(env, modules::get, SimpleTopLevelIndex.of(classes.keySet()));
    }

    private static boolean emit(Path cwd, TurbineOptions opts, ClassPath cp, ClassPath boot) throws IOException {
        var processors = Processing.ProcessorInfo.create(ImmutableList.of(), null, ImmutableMap.of(),
                opts.languageVersion().sourceVersion());
        var bound = Binder.bind(parse(cwd, opts), cp, processors, boot, Optional.empty());
        var lower = Lower.LowerOptions.builder()
                .languageVersion(opts.languageVersion())
                .emitPrivateFields(opts.javacOpts().contains("-XDturbine.emitPrivateFields"))
                .methodParameters(!opts.javacOpts().contains("-XDturbine.noMethodParameters"))
                .build();
        var lowered = Lower.lowerAll(lower, bound.units(), bound.modules(), bound.classPathEnv());
        writeOutputs(cwd, opts, boot, bound, lowered);
        return true;
    }

    private static ImmutableList<Tree.CompUnit> parse(Path cwd, TurbineOptions opts) throws IOException {
        var units = ImmutableList.<Tree.CompUnit>builder();
        for (String source : opts.sources()) {
            units.add(Parser.parse(new SourceFile(source, Files.readString(cwd.resolve(source)))));
        }
        for (String sourceJar : opts.sourceJars()) {
            try (var zip = new ZipFile(cwd.resolve(sourceJar).toFile())) {
                var entries = zip.entries();
                while (entries.hasMoreElements()) {
                    var entry = entries.nextElement();
                    if (!entry.getName().endsWith(".java")) continue;
                    try (var in = zip.getInputStream(entry)) {
                        String text = new String(in.readAllBytes(), StandardCharsets.UTF_8);
                        units.add(Parser.parse(new SourceFile(entry.getName(), text)));
                    }
                }
            }
        }
        return units.build();
    }

    private static void writeOutputs(Path cwd, TurbineOptions opts, ClassPath boot,
                                     Binder.BindingResult bound, Lower.Lowered lowered) throws IOException {
        if (opts.outputDeps().isPresent()) {
            var deps = Dependencies.collectDeps(opts.targetLabel(), boot, bound, lowered);
            Path path = cwd.resolve(opts.outputDeps().get());
            Files.createDirectories(path.getParent());
            try (var out = new BufferedOutputStream(Files.newOutputStream(path))) {
                deps.writeTo(out);
            }
        }
        var transitive = Transitive.collectDeps(boot, bound);
        Path output = cwd.resolve(opts.output().orElseThrow());
        try (var jar = new JarOutputStream(new BufferedOutputStream(Files.newOutputStream(output)))) {
            if (opts.targetLabel().isPresent()) {
                var manifest = new Manifest();
                var attributes = manifest.getMainAttributes();
                attributes.putValue("Manifest-Version", "1.0");
                attributes.putValue("Created-By", "bazel");
                attributes.putValue("Target-Label", opts.targetLabel().get());
                opts.injectingRuleKind().ifPresent(kind -> attributes.putValue("Injecting-Rule-Kind", kind));
                var bytes = new ByteArrayOutputStream();
                manifest.write(bytes);
                write(jar, "META-INF/", new byte[0]);
                write(jar, "META-INF/MANIFEST.MF", bytes.toByteArray());
            }
            for (var entry : transitive.entrySet()) {
                write(jar, ClassPathBinder.TRANSITIVE_PREFIX + entry.getKey()
                        + ClassPathBinder.TRANSITIVE_SUFFIX, entry.getValue());
            }
            for (var entry : lowered.bytes().entrySet()) {
                write(jar, entry.getKey() + ".class", entry.getValue());
            }
        }
    }

    // Keep paths, symbol bindings and lookup order local to the job, not the byte cache.
    private record Classes(Env<ClassSymbol, BytecodeBoundClass> env, Env<ModuleSymbol, ModuleInfo> moduleEnv,
                           TopLevelIndex index) implements ClassPath {
        @Override public Supplier<byte[]> resource(String name) { return null; }
    }

    private static ClassPath bind(Path cwd, Iterable<String> jars, McjNosToolWorker.JarCache cache)
            throws IOException {
        var classes = new LinkedHashMap<ClassSymbol, Supplier<BytecodeBoundClass>>();
        var stubs = new LinkedHashMap<ClassSymbol, Supplier<BytecodeBoundClass>>();
        Env<ClassSymbol, BytecodeBoundClass> env = symbol -> {
            var value = classes.get(symbol);
            return value == null ? null : value.get();
        };
        for (String jar : jars) {
            Path path = cwd.resolve(jar);
            var entries = cache.entries(path);
            if (entries == null) return null;
            Path origin = Path.of(jar);
            var manifest = entries.get("META-INF/MANIFEST.MF");
            if (manifest != null) {
                var attrs = new Manifest(new ByteArrayInputStream(manifest)).getMainAttributes();
                String original = attrs.getValue("Original-Jar-Path");
                if (original != null) origin = Path.of(original);
            }
            for (var entry : entries.entrySet()) {
                String name = entry.getKey();
                var map = classes;
                if (name.startsWith(ClassPathBinder.TRANSITIVE_PREFIX)) {
                    if (!name.endsWith(ClassPathBinder.TRANSITIVE_SUFFIX)) continue;
                    name = name.substring(ClassPathBinder.TRANSITIVE_PREFIX.length(),
                            name.length() - ClassPathBinder.TRANSITIVE_SUFFIX.length());
                    map = stubs;
                } else {
                    if (!name.endsWith(".class")) continue;
                    if (name.equals("module-info.class") || name.endsWith("/module-info.class")) return null;
                    name = name.substring(0, name.length() - ".class".length());
                }
                var symbol = new ClassSymbol(name);
                map.putIfAbsent(symbol, BytecodeBoundClass.lazy(symbol, entry::getValue, env, origin));
            }
        }
        // Direct definitions anywhere on the classpath win over transitive stubs.
        stubs.forEach(classes::putIfAbsent);
        return new Classes(env, symbol -> null, SimpleTopLevelIndex.of(classes.keySet()));
    }

    // Match Turbine's deterministic STORED entries, including its local DOS timestamp.
    private static void write(JarOutputStream jar, String name, byte[] bytes) throws IOException {
        var entry = new JarEntry(name);
        entry.setTimeLocal(LocalDateTime.of(2010, 1, 1, 0, 0));
        entry.setMethod(JarEntry.STORED);
        entry.setSize(bytes.length);
        var crc = new CRC32();
        crc.update(bytes);
        entry.setCrc(crc.getValue());
        jar.putNextEntry(entry);
        jar.write(bytes);
        jar.closeEntry();
    }
}
