import com.android.tools.r8.ClassFileResourceProvider;
import com.android.tools.r8.D8;
import com.android.tools.r8.D8Command;
import com.android.tools.r8.ParseFlagPrinter;
import com.android.tools.r8.ProgramResource;
import com.android.tools.r8.Version;
import com.android.tools.r8.origin.ArchiveEntryOrigin;
import com.android.tools.r8.origin.Origin;
import com.android.tools.r8.origin.PathOrigin;
import java.io.BufferedOutputStream;
import java.io.IOException;
import java.io.InterruptedIOException;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.time.LocalDateTime;
import java.time.ZoneId;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.zip.CRC32;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

/**
 * Optional D8 adapter for McjNosToolWorker. Example (stock JDK 23, SDK D8, trusted inputs):
 * <pre>
 *   w=$(mktemp -d)
 *   "$JAVA_HOME/bin/javac" --release 17 -cp "$D8_JAR:$TURBINE" -d "$w/bin" \
 *       runner/McjNos{ToolWorker,D8Bridge,MultiWorker}.java
 *   unzip -q "$D8_JAR" -d "$w/d8"; unzip -q "$TURBINE" -d "$w/turbine"
 *   mcj-nos checkpoint "$w/im" --wait-stdin "$w/ready" -- "$JAVA_HOME/bin/java" \
 *       -XX:-UsePerfData -XX:+DisableAttachMechanism -XX:+UseParallelGC \
 *       -XX:ParallelGCThreads=2 -XX:CICompilerCount=2 -Xmx2g -cp "$w/bin:$w/d8:$w/turbine" \
 *       McjNosToolWorker "$w/ready" --cache-jars --cache-stats
 *   mcj-nos pool run "$w/im" --autostart -W 1 -- --tool fuse-javac-d8 \
 *       --javac-out out.javac.jar --exclude-r --async-javac-jar --compliment-jar siblings.jar \
 *       --javac -proc:none -cp deps.jar:siblings.jar --release 17 A.java R.java \
 *       --d8 --classpath deps.jar --lib "$ANDROID_JAR" --min-api 29 --intermediate \
 *       --file-per-class-file --output out.dex.jar
 *   mcj-nos pool --shutdown "$w/im"
 * </pre>
 * Use separate, unpacked tool directories to avoid JVM class loader JAR descriptors.
 * Omit MultiWorker and turbine for D8-only use. Use {@code --tool d8} followed by ordinary
 * D8 arguments for standalone dexing. Fusion requires non-module javac with -proc:none;
 * --javac-out replaces -d and contains only this job's classes, including R. Supply the
 * optional unchanged siblings as --compliment-jar for D8 and explicitly on javac's -cp.
 * --exclude-r moves R and its nested classes to the D8 classpath, not the dex program.
 * All input and output paths must be distinct. Keep tool directories immutable.
 */
public final class McjNosD8Bridge implements McjNosToolWorker.DexTool {
    // Only constructed on the first D8 request, after checkpoint. The writer
    // never touches the LRU or the wire and is joined before each reply.
    private final ExecutorService writer = Executors.newSingleThreadExecutor(task -> {
        Thread t = new Thread(task, "javac-jar");
        t.setDaemon(true);
        return t;
    });

    private static boolean isR(String path) {
        String name = path.substring(path.lastIndexOf('/') + 1);
        return name.equals("R.class") || (name.startsWith("R$") && name.endsWith(".class"));
    }

    private static final class Provider implements ClassFileResourceProvider {
        private final Origin origin;
        private final Map<String, byte[]> classes;

        Provider(Path jar, Map<String, byte[]> classes) {
            this.origin = new PathOrigin(jar);
            this.classes = classes;
        }

        @Override public Set<String> getClassDescriptors() { return classes.keySet(); }

        @Override public ProgramResource getProgramResource(String descriptor) {
            byte[] data = classes.get(descriptor);
            if (data == null) return null;
            String path = descriptor.substring(1, descriptor.length() - 1) + ".class";
            return ProgramResource.fromBytes(new ArchiveEntryOrigin(path, origin),
                    ProgramResource.Kind.CF, data, Set.of(descriptor));
        }
    }

    private record Dependency(Path path, boolean library) {
        void attach(D8Command.Builder builder, McjNosToolWorker.JarCache cache) throws IOException {
            String name = path.toString();
            boolean archive = name.endsWith(".jar") || name.endsWith(".zip");
            var classes = cache != null && archive ? cache.dexClasses(path) : null;
            if (classes != null) {
                var provider = new Provider(path, classes);
                if (library) builder.addLibraryResourceProvider(provider);
                else builder.addClasspathResourceProvider(provider);
            } else if (library) builder.addLibraryFiles(path);
            else builder.addClasspathFiles(path);
        }
    }

    // Delegate flag semantics to D8 rather than translating --min-api, debug
    // mode, output formats, etc. Only extract dependency roots and resolve paths.
    private static D8Command.Builder parse(Path cwd, List<String> args, List<Dependency> deps,
                                            Path javacOut) throws IOException {
        var cli = new ArrayList<String>();
        boolean output = false;
        var it = McjNosToolWorker.expand(cwd, args).iterator();
        while (it.hasNext()) {
            String arg = it.next();
            switch (arg) {
                case "--classpath", "--lib" -> {
                    Path path = cwd.resolve(it.next());
                    if (arg.equals("--lib") && Files.isDirectory(path)) {
                        // D8 recognizes JDK homes in its own CLI parser.
                        cli.add(arg);
                        cli.add(path.toString());
                    } else deps.add(new Dependency(path, arg.equals("--lib")));
                }
                case "--min-api", "--thread-count" -> { cli.add(arg); cli.add(it.next()); }
                case "--output", "--globals", "--globals-output", "--pg-map", "--desugared-lib",
                     "--desugared-lib-pg-conf-output", "--main-dex-rules", "--main-dex-list",
                     "--main-dex-list-output", "--startup-profile", "--art-profile" -> {
                    Path path = cwd.resolve(it.next());
                    if (arg.equals("--output")) {
                        output = true;
                        if (javacOut != null && path.normalize().equals(javacOut.normalize()))
                            throw new IOException("javac and D8 outputs must differ");
                    }
                    cli.add(arg);
                    cli.add(path.toString());
                    if (arg.equals("--art-profile")) cli.add(cwd.resolve(it.next()).toString());
                }
                default -> {
                    cli.add(arg.startsWith("-") ? arg : cwd.resolve(arg).toString());
                    if (arg.startsWith("--map-diagnostics")) { cli.add(it.next()); cli.add(it.next()); }
                }
            }
        }
        if (!output) cli.addAll(List.of("--output", cwd.toString()));
        return D8Command.parse(cli.toArray(String[]::new), Origin.unknown());
    }

    private static void writeJar(Path path, Map<String, byte[]> classes) throws IOException {
        // ZipEntry.setTimeLocal at exactly the 1980 sentinel can introduce
        // extended timestamps. Use local DOS epoch via setTime instead.
        long epoch = LocalDateTime.of(1980, 1, 1, 0, 0).atZone(ZoneId.systemDefault()).toInstant().toEpochMilli();
        try (var zip = new ZipOutputStream(new BufferedOutputStream(Files.newOutputStream(path)))) {
            var crc = new CRC32();
            for (var item : classes.entrySet()) { // TreeMap, sorted by entry name
                var entry = new ZipEntry(item.getKey());
                byte[] bytes = item.getValue();
                crc.reset();
                crc.update(bytes);
                entry.setMethod(ZipEntry.STORED);
                entry.setTime(epoch);
                entry.setSize(bytes.length);
                entry.setCrc(crc.getValue());
                zip.putNextEntry(entry);
                zip.write(bytes);
                zip.closeEntry();
            }
        }
    }

    // try-with-resources suppresses a secondary write error on a D8 failure.
    // Never race cleanup with the writer, even if our waiter is interrupted.
    private record JarWrite(Future<Void> pending) implements AutoCloseable {
        @Override public void close() throws ExecutionException, InterruptedIOException {
            if (pending == null) return;
            boolean interrupted = false;
            try {
                for (;;) {
                    try {
                        pending.get();
                        break;
                    } catch (InterruptedException e) {
                        interrupted = true;
                    }
                }
            } finally {
                if (interrupted) Thread.currentThread().interrupt();
            }
            if (interrupted) throw new InterruptedIOException("interrupted waiting for javac JAR");
        }
    }

    @Override public void run(Path cwd, List<String> args, McjNosToolWorker.JarCache cache,
                              McjNosToolWorker.Fusion fusion) throws Exception {
        Path outputJar = fusion == null ? null : fusion.outputJar();
        var deps = new ArrayList<Dependency>();
        var builder = parse(cwd, args, deps, outputJar);
        if (builder.isPrintHelp() || builder.isPrintVersion()) {
            if (outputJar != null) throw new IOException("help/version not supported in fused jobs");
            if (builder.isPrintHelp()) {
                var text = new StringBuilder();
                new ParseFlagPrinter().addFlags(D8Command.getParseFlagsInformation()).appendLinesToBuilder(text);
                System.out.print(text);
            } else System.out.println("D8 " + Version.getVersionString());
            return;
        }
        if (fusion != null) {
            var origin = new PathOrigin(outputJar);
            var resources = new HashMap<String, byte[]>();
            for (var item : fusion.classes().entrySet()) {
                String name = item.getKey();
                if (fusion.excludeR() && isR(name)) resources.put(McjNosToolWorker.descriptor(name), item.getValue());
                else builder.addClassProgramData(item.getValue(), new ArchiveEntryOrigin(name, origin));
            }
            if (!resources.isEmpty()) builder.addClasspathResourceProvider(new Provider(outputJar, resources));
            if (fusion.compliment() != null) new Dependency(fusion.compliment(), false).attach(builder, cache);
        }
        for (var dep : deps) dep.attach(builder, cache);
        var command = builder.build();
        if (fusion == null) {
            D8.run(command);
            return;
        }
        // Publish only after both stages succeed. Even a failed D8 job must
        // wait for the writer before touching the temporary file or replying.
        Path parent = outputJar.toAbsolutePath().getParent();
        if (parent == null) throw new IOException("invalid javac output: " + outputJar);
        Files.createDirectories(parent);
        Path temp = Files.createTempFile(parent, ".javac-", ".tmp");
        try {
            Future<Void> pending = null;
            if (fusion.async()) pending = writer.submit(() -> { writeJar(temp, fusion.classes()); return null; });
            else writeJar(temp, fusion.classes());
            var write = new JarWrite(pending);
            try (write) {
                D8.run(command);
            }
            try {
                Files.move(temp, outputJar, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
            } catch (AtomicMoveNotSupportedException e) {
                Files.move(temp, outputJar, StandardCopyOption.REPLACE_EXISTING);
            }
        } finally {
            Files.deleteIfExists(temp);
        }
    }
}
