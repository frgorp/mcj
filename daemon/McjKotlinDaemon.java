import java.io.*;
import java.lang.reflect.*;
import java.net.*;
import java.nio.channels.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.security.MessageDigest;
import java.util.*;
import java.util.concurrent.*;

import org.jetbrains.kotlin.buildtools.api.*;
import org.jetbrains.kotlin.buildtools.api.jvm.*;

/**
 * mcjd — Persistent hot-JIT Kotlin K2 + Compose + Serialization incremental compiler daemon.
 *
 * Keeps Kotlin's CompilationService, classpath snapshots, and incremental compilation caches
 * warm in memory across edits so Android projects (like memories & classicmaclauncher) compile
 * in a fraction of Gradle's time with zero JVM startup or AGP task overhead.
 */
public final class McjKotlinDaemon {
    private static final Map<String, ProjectId.ProjectUUID> PROJECT_IDS = new ConcurrentHashMap<>();
    private static final Map<String, File> SNAPSHOT_CACHE = new ConcurrentHashMap<>();
    private static CompilationService SERVICE;
    private static volatile boolean RUNNING = true;

    public static void main(String[] args) throws Exception {
        if (args.length < 1) {
            System.err.println("Usage: McjKotlinDaemon <unix-socket-path>");
            System.exit(1);
        }
        String sockPathStr = args[0];
        Path sockPath = Paths.get(sockPathStr);
        Files.deleteIfExists(sockPath);

        long t0 = System.nanoTime();
        SERVICE = CompilationService.loadImplementation(McjKotlinDaemon.class.getClassLoader());
        long initMs = (System.nanoTime() - t0) / 1_000_000L;
        System.err.println("[mcjd] loaded Kotlin " + SERVICE.getCompilerVersion() + " in " + initMs + " ms, listening on " + sockPathStr);

        UnixDomainSocketAddress addr = UnixDomainSocketAddress.of(sockPath);
        try (ServerSocketChannel server = ServerSocketChannel.open(StandardProtocolFamily.UNIX)) {
            server.bind(addr);
            Runtime.getRuntime().addShutdownHook(new Thread(() -> {
                try { Files.deleteIfExists(sockPath); } catch (IOException ignored) {}
            }));
            while (RUNNING) {
                SocketChannel client;
                try {
                    client = server.accept();
                } catch (IOException e) {
                    if (!RUNNING) break;
                    continue;
                }
                handleClient(client);
            }
        } finally {
            Files.deleteIfExists(sockPath);
        }
    }

    private static void handleClient(SocketChannel ch) {
        try (SocketChannel c = ch;
             BufferedReader in = new BufferedReader(new InputStreamReader(Channels.newInputStream(c), StandardCharsets.UTF_8));
             PrintWriter out = new PrintWriter(new OutputStreamWriter(Channels.newOutputStream(c), StandardCharsets.UTF_8), true)) {

            String cmd = in.readLine();
            if (cmd == null) return;
            if ("PING".equals(cmd)) {
                out.println("PONG " + SERVICE.getCompilerVersion());
                return;
            }
            if ("STOP".equals(cmd)) {
                out.println("BYE");
                RUNNING = false;
                return;
            }
            if ("COMPILE".equals(cmd)) {
                Map<String, List<String>> req = new HashMap<>();
                String line;
                while ((line = in.readLine()) != null) {
                    if ("END".equals(line)) break;
                    int eq = line.indexOf('=');
                    if (eq > 0) {
                        String k = line.substring(0, eq);
                        String v = line.substring(eq + 1);
                        req.computeIfAbsent(k, x -> new ArrayList<>()).add(v);
                    }
                }
                long t0 = System.nanoTime();
                StringBuilder logBuf = new StringBuilder();
                int exitCode = runCompile(req, logBuf);
                double ms = (System.nanoTime() - t0) / 1_000_000.0;
                out.println("EXIT=" + exitCode);
                out.printf(Locale.US, "MS=%.2f%n", ms);
                String logs = logBuf.toString();
                if (!logs.isEmpty()) {
                    for (String l : logs.split("\n")) {
                        out.println("LOG=" + l);
                    }
                }
                out.println("END");
            }
        } catch (Throwable t) {
            t.printStackTrace(System.err);
        }
    }

    private static String first(Map<String, List<String>> req, String key, String def) {
        List<String> l = req.get(key);
        return (l != null && !l.isEmpty()) ? l.get(0) : def;
    }

    private static List<String> all(Map<String, List<String>> req, String key) {
        List<String> l = req.get(key);
        return l != null ? l : Collections.emptyList();
    }

    private static File getOrCreateClasspathSnapshot(File cpEntry, File snapDir) throws Exception {
        String key = cpEntry.getAbsolutePath() + "|" + cpEntry.length() + "|" + cpEntry.lastModified();
        File cached = SNAPSHOT_CACHE.get(key);
        if (cached != null && cached.isFile()) return cached;

        MessageDigest md = MessageDigest.getInstance("SHA-1");
        byte[] digest = md.digest(key.getBytes(StandardCharsets.UTF_8));
        StringBuilder hex = new StringBuilder();
        for (int i = 0; i < 8; i++) hex.append(String.format("%02x", digest[i]));
        File snapFile = new File(snapDir, hex + ".snap");
        if (!snapFile.isFile()) {
            ClasspathEntrySnapshot snap = SERVICE.calculateClasspathSnapshot(cpEntry, ClassSnapshotGranularity.CLASS_MEMBER_LEVEL);
            snap.saveSnapshot(snapFile);
        }
        SNAPSHOT_CACHE.put(key, snapFile);
        return snapFile;
    }

    private static int runCompile(Map<String, List<String>> req, StringBuilder logBuf) {
        try {
            String projectIdStr = first(req, "project_id", "default");
            String projectRoot = first(req, "project_root", ".");
            String buildDir = first(req, "build_dir", "/tmp/mcj-ic");
            String outputDir = first(req, "output_dir", "/tmp/mcj-out");
            String jvmTarget = first(req, "jvm_target", "17");
            String moduleName = first(req, "module_name", "app");
            boolean incremental = "1".equals(first(req, "incremental", "1"));
            boolean cpUnchanged = "1".equals(first(req, "cp_unchanged", "0"));
            boolean cleanCache = "1".equals(first(req, "clean_cache", "0"));

            List<String> cpList = all(req, "cp");
            List<String> pluginJars = all(req, "plugin");
            List<String> pluginOpts = all(req, "plugin_opt");
            List<String> sourcePaths = all(req, "src");
            List<String> modPaths = all(req, "mod");
            List<String> remPaths = all(req, "rem");

            File outDirFile = new File(outputDir);
            outDirFile.mkdirs();
            File workDir = new File(buildDir, "ic-work");
            if (cleanCache && workDir.exists()) {
                deleteRecursive(workDir);
            }
            workDir.mkdirs();
            File snapDir = new File(buildDir, "cp-snaps");
            snapDir.mkdirs();

            ProjectId.ProjectUUID pid = PROJECT_IDS.computeIfAbsent(projectIdStr,
                k -> new ProjectId.ProjectUUID(UUID.nameUUIDFromBytes(k.getBytes(StandardCharsets.UTF_8))));

            CompilerExecutionStrategyConfiguration strategy =
                SERVICE.makeCompilerExecutionStrategyConfiguration().useInProcessStrategy();

            JvmCompilationConfiguration jvmCfg = SERVICE.makeJvmCompilationConfiguration();
            jvmCfg.useLogger(new KotlinLogger() {
                @Override public boolean isDebugEnabled() { return false; }
                @Override public void error(String msg, Throwable t) {
                    logBuf.append("e: ").append(msg).append('\n');
                    if (t != null) logBuf.append(t).append('\n');
                }
                @Override public void warn(String msg) {
                    // suppress noisy warnings during fast iteration unless needed
                }
                @Override public void info(String msg) {}
                @Override public void debug(String msg) {}
                @Override public void lifecycle(String msg) {}
            });

            List<File> sources = new ArrayList<>(sourcePaths.size());
            for (String s : sourcePaths) sources.add(new File(s));

            if (incremental) {
                List<File> snapFiles = new ArrayList<>(cpList.size());
                // Compute missing snapshots in parallel!
                List<File> validCp = new ArrayList<>(cpList.size());
                for (String c : cpList) {
                    File f = new File(c);
                    if (f.exists()) validCp.add(f);
                }
                File[] snapArr = new File[validCp.size()];
                validCp.parallelStream().forEach(f -> {
                    try {
                        File sf = getOrCreateClasspathSnapshot(f, snapDir);
                        int idx = validCp.indexOf(f);
                        if (idx >= 0) snapArr[idx] = sf;
                    } catch (Throwable ignored) {}
                });
                for (File sf : snapArr) if (sf != null) snapFiles.add(sf);

                File shrunkSnap = new File(workDir, "shrunk-classpath-snapshot.bin");
                ClasspathSnapshotBasedIncrementalCompilationApproachParameters icParams =
                    new ClasspathSnapshotBasedIncrementalCompilationApproachParameters(snapFiles, shrunkSnap);

                ClasspathSnapshotBasedIncrementalJvmCompilationConfiguration icCfg =
                    jvmCfg.makeClasspathSnapshotBasedIncrementalCompilationConfiguration();
                icCfg.setRootProjectDir(new File(projectRoot));
                icCfg.setBuildDir(new File(buildDir));
                icCfg.keepIncrementalCompilationCachesInMemory(true);
                icCfg.usePreciseJavaTracking(true);
                icCfg.usePreciseCompilationResultsBackup(true);
                icCfg.assureNoClasspathSnapshotsChanges(cpUnchanged && shrunkSnap.isFile());

                SourcesChanges changes;
                if (!modPaths.isEmpty() || !remPaths.isEmpty()) {
                    List<File> mods = new ArrayList<>();
                    for (String m : modPaths) mods.add(new File(m));
                    List<File> rems = new ArrayList<>();
                    for (String r : remPaths) rems.add(new File(r));
                    changes = new SourcesChanges.Known(mods, rems);
                } else {
                    changes = SourcesChanges.ToBeCalculated.INSTANCE;
                }

                jvmCfg.useIncrementalCompilation(workDir, changes, icParams, icCfg);
            }

            // Build kotlinc arguments
            List<String> kargs = new ArrayList<>();
            kargs.add("-d"); kargs.add(outputDir);
            kargs.add("-module-name"); kargs.add(moduleName);
            kargs.add("-jvm-target"); kargs.add(jvmTarget);
            kargs.add("-no-stdlib");
            kargs.add("-no-reflect");
            // Emit pure StringBuilder & synthetic lambda classes so mcj's native DEX backend needs zero invokedynamic!
            kargs.add("-Xstring-concat=inline");
            kargs.add("-Xlambdas=class");
            kargs.add("-Xsam-conversions=class");
            kargs.add("-Xskip-prerelease-check");

            if (!cpList.isEmpty()) {
                kargs.add("-classpath");
                kargs.add(String.join(File.pathSeparator, cpList));
            }
            for (String pj : pluginJars) {
                kargs.add("-Xplugin=" + pj);
            }
            for (String po : pluginOpts) {
                kargs.add("-P");
                kargs.add(po);
            }

            CompilationResult result = SERVICE.compileJvm(pid, strategy, jvmCfg, sources, kargs);
            return result == CompilationResult.COMPILATION_SUCCESS ? 0 : 1;
        } catch (Throwable t) {
            StringWriter sw = new StringWriter();
            t.printStackTrace(new PrintWriter(sw));
            logBuf.append(sw.toString());
            return 2;
        }
    }

    private static void deleteRecursive(File f) {
        if (f.isDirectory()) {
            File[] kids = f.listFiles();
            if (kids != null) for (File k : kids) deleteRecursive(k);
        }
        f.delete();
    }
}
