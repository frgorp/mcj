import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.security.MessageDigest;
import java.util.*;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.ThreadLocalRandom;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

import org.jetbrains.kotlin.buildtools.api.*;
import org.jetbrains.kotlin.buildtools.api.jvm.*;

/**
 * McjKotlinRunner — One-shot and mcj-nos piggyback/zygote-restored Kotlin K2 + Compose +
 * Serialization incremental compiler runner.
 *
 * Uses disk-backed global (for immutable external JARs) and project-local (for mutable dirs/JARs)
 * classpath snapshots plus incremental compilation caches under `build_dir`, and exits immediately
 * upon completion unless `checkpoint_ready` is requested for an mcj-nos piggyback checkpoint
 * (no persistent background daemon or sockets).
 */
public final class McjKotlinRunner {
    public static void main(String[] args) {
        try {
            if (args.length == 1 && "--nos-loop".equals(args[0])) {
                runLoop(System.in, true);
                return;
            }
            if (args.length >= 1) {
                try (InputStream fis = new FileInputStream(args[0])) {
                    runOnce(fis);
                }
            } else {
                runLoop(System.in, true);
            }
        } catch (Throwable t) {
            t.printStackTrace(System.err);
            System.exit(2);
        }
    }

    private static Map<String, List<String>> readRequest(InputStream reqStream) throws IOException {
        Map<String, List<String>> req = new HashMap<>();
        BufferedReader in = new BufferedReader(new InputStreamReader(reqStream, StandardCharsets.UTF_8));
        String line;
        while ((line = in.readLine()) != null) {
            if ("COMPILE".equals(line)) continue;
            if ("END".equals(line)) break;
            int eq = line.indexOf('=');
            if (eq > 0) {
                String k = line.substring(0, eq);
                String v = line.substring(eq + 1);
                req.computeIfAbsent(k, x -> new ArrayList<>()).add(v);
            }
        }
        return req;
    }

    private static void emitResponse(int exitCode, double ms, String logs) {
        PrintWriter out = new PrintWriter(new OutputStreamWriter(System.out, StandardCharsets.UTF_8), true);
        out.println("EXIT=" + exitCode);
        out.printf(Locale.US, "MS=%.2f%n", ms);
        if (!logs.isEmpty()) {
            for (String l : logs.split("\n")) {
                out.println("LOG=" + l);
            }
        }
        out.println("END");
        out.flush();
        System.out.flush();
        System.err.flush();
    }

    private static void runOnce(InputStream reqStream) throws IOException {
        Map<String, List<String>> req = readRequest(reqStream);
        if (req.isEmpty()) {
            System.exit(2);
        }
        long t0 = System.nanoTime();
        StringBuilder logBuf = new StringBuilder();
        int exitCode = runCompile(req, logBuf, false);
        double ms = (System.nanoTime() - t0) / 1_000_000.0;
        emitResponse(exitCode, ms, logBuf.toString());
        System.exit(exitCode);
    }

    /**
     * Request loop for mcj-nos piggyback checkpointing and restored runs.
     *
     * Normal restored builds omit `checkpoint_ready`, so the runner compiles once, writes the
     * protocol response, and exits immediately. Piggyback and restore-then-checkpoint builds
     * supply `checkpoint_ready=<path>`: on compilation success the runner writes the response,
     * releases Kotlin VFS/ZIP/mmap caches, runs GC/Cleaner settling, verifies no forbidden
     * mutable project paths remain open, atomically creates `checkpoint_ready`, and loops back
     * to block in SYS_read(0) for mcj-nos capture. On compilation failure (exitCode != 0), the
     * runner emits diagnostics and exits without creating `checkpoint_ready`.
     */
    private static void runLoop(InputStream reqStream, boolean allowCheckpoint) throws Exception {
        while (true) {
            Map<String, List<String>> req = readRequest(reqStream);
            if (req.isEmpty()) {
                System.exit(2);
            }
            String checkpointReady = allowCheckpoint ? first(req, "checkpoint_ready", "") : "";
            boolean willCheckpoint = !checkpointReady.isEmpty();

            long t0 = System.nanoTime();
            StringBuilder logBuf = new StringBuilder();
            int exitCode = runCompile(req, logBuf, willCheckpoint);
            double ms = (System.nanoTime() - t0) / 1_000_000.0;

            emitResponse(exitCode, ms, logBuf.toString());

            if (exitCode != 0 || !willCheckpoint) {
                System.exit(exitCode);
            }

            List<Path> forbidRoots = new ArrayList<>();
            for (String fr : all(req, "forbid_root")) {
                if (!fr.isEmpty()) forbidRoots.add(toCanonicalPath(new File(fr)));
            }
            // Drop request and log references before GC so transient heap is reclaimed cleanly.
            req = null;
            logBuf = null;

            settleBeforeCheckpoint(forbidRoots);

            Path readyFile = Paths.get(checkpointReady);
            Path parent = readyFile.getParent();
            if (parent != null) Files.createDirectories(parent);
            Path readyTmp = readyFile.resolveSibling(readyFile.getFileName().toString() + ".tmp");
            Files.writeString(readyTmp, "READY\n", StandardCharsets.UTF_8);
            Files.move(readyTmp, readyFile, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
        }
    }

    private static void settleBeforeCheckpoint(List<Path> forbidRoots) throws InterruptedException {
        // Compact transient compile heap (ParallelGC shrinks committed generations incrementally
        // across full GCs) and allow Cleaners/Finalizers to close ZipFile FDs/mmaps.
        Runtime rt = Runtime.getRuntime();
        long prevTotal = rt.totalMemory();
        for (int i = 0; i < 6; i++) {
            System.gc();
            if (i == 0) System.runFinalization();
            Thread.sleep(30);
            long curTotal = rt.totalMemory();
            if (i >= 1 && prevTotal - curTotal < (16L << 20)) {
                break;
            }
            prevTotal = curTotal;
        }
        Thread.sleep(20);

        List<String> leaks = findForbiddenOpenPaths(forbidRoots);
        for (int attempt = 0; attempt < 6 && !leaks.isEmpty(); attempt++) {
            System.gc();
            System.runFinalization();
            Thread.sleep(50);
            leaks = findForbiddenOpenPaths(forbidRoots);
        }
        if (!leaks.isEmpty()) {
            for (String leak : leaks) {
                System.err.println("NOS_MUTABLE_LEAK=" + leak);
            }
        }
        System.out.flush();
        System.err.flush();
    }

    private static boolean isForbiddenPath(String target, List<Path> forbidRoots) {
        if (target == null || !target.startsWith("/")) return false;
        try {
            Path tp = Paths.get(target).normalize();
            for (Path root : forbidRoots) {
                if (tp.startsWith(root)) return true;
            }
        } catch (InvalidPathException ignored) {}
        return false;
    }

    private static List<String> findForbiddenOpenPaths(List<Path> forbidRoots) {
        if (forbidRoots.isEmpty()) return Collections.emptyList();
        Set<String> found = new LinkedHashSet<>();

        Path fdDir = Paths.get("/proc/self/fd");
        if (Files.isDirectory(fdDir)) {
            try (DirectoryStream<Path> ds = Files.newDirectoryStream(fdDir)) {
                for (Path entry : ds) {
                    try {
                        String target = Files.readSymbolicLink(entry).toString();
                        if (isForbiddenPath(target, forbidRoots)) {
                            found.add("fd:" + target);
                        }
                    } catch (IOException ignored) {}
                }
            } catch (IOException ignored) {}
        }

        Path mapsFile = Paths.get("/proc/self/maps");
        if (Files.isRegularFile(mapsFile)) {
            try (BufferedReader br = Files.newBufferedReader(mapsFile, StandardCharsets.UTF_8)) {
                String line;
                while ((line = br.readLine()) != null) {
                    int slash = line.indexOf('/');
                    if (slash < 0) continue;
                    String target = line.substring(slash).trim();
                    if (target.endsWith(" (deleted)")) {
                        target = target.substring(0, target.length() - " (deleted)".length());
                    }
                    if (isForbiddenPath(target, forbidRoots)) {
                        found.add("map:" + target);
                    }
                }
            } catch (IOException ignored) {}
        }

        return new ArrayList<>(found);
    }

    private static String first(Map<String, List<String>> req, String key, String def) {
        List<String> l = req.get(key);
        return (l != null && !l.isEmpty()) ? l.get(0) : def;
    }

    private static List<String> all(Map<String, List<String>> req, String key) {
        List<String> l = req.get(key);
        return l != null ? l : Collections.emptyList();
    }

    private static Path toCanonicalPath(File f) {
        try {
            return f.toPath().toRealPath();
        } catch (IOException e) {
            return f.toPath().toAbsolutePath().normalize();
        }
    }

    private static boolean isUnderAny(Path p, List<Path> roots) {
        for (Path r : roots) {
            if (p.startsWith(r)) return true;
        }
        return false;
    }

    private static File resolveRegularFileSnapshotPath(
            File cpEntry,
            File localSnapDir,
            File globalSnapDir,
            List<Path> mutableRoots) throws Exception {
        MessageDigest md = MessageDigest.getInstance("SHA-1");
        File targetDir = localSnapDir;
        Path canon = toCanonicalPath(cpEntry);
        if (globalSnapDir != null && cpEntry.getName().endsWith(".jar") && !isUnderAny(canon, mutableRoots)) {
            targetDir = globalSnapDir;
        }
        String key = canon.toString() + "|" + cpEntry.length() + "|" + cpEntry.lastModified();
        md.update(key.getBytes(StandardCharsets.UTF_8));
        byte[] digest = md.digest();
        StringBuilder hex = new StringBuilder(digest.length * 2);
        for (byte b : digest) hex.append(String.format("%02x", b));
        return new File(targetDir, hex + ".snap");
    }

    private static File getOrCreateClasspathSnapshot(
            CompilationService service,
            File cpEntry,
            File localSnapDir,
            File globalSnapDir,
            List<Path> mutableRoots,
            AtomicInteger hits,
            AtomicInteger misses) throws Exception {
        File snapFile;
        if (cpEntry.isDirectory()) {
            // Directory mtime/length do not change when nested .class files are rewritten;
            // hash sorted relative paths and file contents so ABI edits never hit stale snapshots.
            MessageDigest md = MessageDigest.getInstance("SHA-1");
            md.update(("DIR|" + cpEntry.getAbsolutePath() + "|").getBytes(StandardCharsets.UTF_8));
            Path root = cpEntry.toPath();
            List<Path> classFiles = new ArrayList<>();
            try (var stream = Files.walk(root)) {
                stream.filter(p -> Files.isRegularFile(p) && p.getFileName().toString().endsWith(".class"))
                      .forEach(classFiles::add);
            }
            Collections.sort(classFiles);
            for (Path p : classFiles) {
                md.update(root.relativize(p).toString().getBytes(StandardCharsets.UTF_8));
                md.update((byte) 0);
                md.update(Files.readAllBytes(p));
                md.update((byte) 0);
            }
            byte[] digest = md.digest();
            StringBuilder hex = new StringBuilder(digest.length * 2);
            for (byte b : digest) hex.append(String.format("%02x", b));
            snapFile = new File(localSnapDir, hex + ".snap");
        } else {
            snapFile = resolveRegularFileSnapshotPath(cpEntry, localSnapDir, globalSnapDir, mutableRoots);
        }
        if (snapFile.isFile()) {
            hits.incrementAndGet();
            return snapFile;
        }
        misses.incrementAndGet();
        ClasspathEntrySnapshot snap = service.calculateClasspathSnapshot(
            cpEntry, ClassSnapshotGranularity.CLASS_MEMBER_LEVEL);
        long rnd = ThreadLocalRandom.current().nextLong();
        String baseName = snapFile.getName();
        File tmpFile = new File(snapFile.getParentFile(), baseName + ".tmp." + Long.toUnsignedString(rnd, 36));
        try {
            snap.saveSnapshot(tmpFile);
            try {
                Files.move(tmpFile.toPath(), snapFile.toPath(),
                           StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
            } catch (AtomicMoveNotSupportedException e) {
                Files.move(tmpFile.toPath(), snapFile.toPath(), StandardCopyOption.REPLACE_EXISTING);
            }
        } catch (Throwable t) {
            tmpFile.delete();
            if (!snapFile.isFile()) throw t;
        }
        return snapFile;
    }

    private static boolean isNonNegativeInt(String s) {
        if (s == null || s.isEmpty() || s.length() > 9) return false;
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c < '0' || c > '9') return false;
        }
        return true;
    }

    private static int runCompile(Map<String, List<String>> req, StringBuilder logBuf, boolean releaseCaches) {
        CompilationService service = null;
        ProjectId.ProjectUUID pid = null;
        int rc = 2;
        try {
            service = CompilationService.loadImplementation(McjKotlinRunner.class.getClassLoader());

            String projectIdStr = first(req, "project_id", "default");
            String projectRoot = first(req, "project_root", ".");
            String buildDir = first(req, "build_dir", "/tmp/mcj-ic");
            String outputDir = first(req, "output_dir", "/tmp/mcj-out");
            String jvmTarget = first(req, "jvm_target", "17");
            String moduleName = first(req, "module_name", "app");
            String globalSnapDirStr = first(req, "global_snap_dir", "");
            String backendThreads = first(req, "backend_threads", "1");
            if (!isNonNegativeInt(backendThreads)) backendThreads = "1";
            boolean incremental = "1".equals(first(req, "incremental", "1"));
            boolean cpUnchanged = "1".equals(first(req, "cp_unchanged", "0"));
            boolean cleanCache = "1".equals(first(req, "clean_cache", "0"));

            List<String> cpList = all(req, "cp");
            List<String> friendPaths = all(req, "friend");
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
            File localSnapDir = new File(buildDir, "cp-snaps");
            localSnapDir.mkdirs();
            File globalSnapDir = null;
            if (!globalSnapDirStr.isEmpty()) {
                globalSnapDir = new File(globalSnapDirStr);
                globalSnapDir.mkdirs();
            }

            List<Path> mutableRoots = new ArrayList<>();
            mutableRoots.add(toCanonicalPath(new File(projectRoot)));
            mutableRoots.add(toCanonicalPath(new File(buildDir)));
            for (String ex : all(req, "exclude_global_root")) {
                if (!ex.isEmpty()) mutableRoots.add(toCanonicalPath(new File(ex)));
            }

            pid = new ProjectId.ProjectUUID(
                UUID.nameUUIDFromBytes(projectIdStr.getBytes(StandardCharsets.UTF_8)));

            CompilerExecutionStrategyConfiguration strategy =
                service.makeCompilerExecutionStrategyConfiguration().useInProcessStrategy();

            JvmCompilationConfiguration jvmCfg = service.makeJvmCompilationConfiguration();
            jvmCfg.useLogger(new KotlinLogger() {
                @Override public boolean isDebugEnabled() { return false; }
                @Override public void error(String msg, Throwable t) {
                    logBuf.append("e: ").append(msg).append('\n');
                    if (t != null) logBuf.append(t).append('\n');
                }
                @Override public void warn(String msg) {}
                @Override public void info(String msg) {}
                @Override public void debug(String msg) {}
                @Override public void lifecycle(String msg) {}
            });

            List<File> sources = new ArrayList<>(sourcePaths.size());
            for (String s : sourcePaths) sources.add(new File(s));

            if (incremental) {
                List<File> validCp = new ArrayList<>(cpList.size());
                for (String c : cpList) {
                    File f = new File(c);
                    if (f.exists()) validCp.add(f);
                }
                final CompilationService svc = service;
                final File gSnap = globalSnapDir;
                final AtomicInteger snapHits = new AtomicInteger(0);
                final AtomicInteger snapMisses = new AtomicInteger(0);
                long snapT0 = System.nanoTime();
                File[] snapArr = new File[validCp.size()];
                // Fast sequential pass for cached regular-file JARs avoids touching
                // ForkJoinPool.commonPool (which otherwise spawns nproc-1 persistent threads
                // frozen into mcj-nos checkpoints). Any misses/directories run on a bounded
                // local ExecutorService that terminates cleanly before checkpointing.
                List<Integer> slowIndices = new ArrayList<>();
                for (int idx = 0; idx < validCp.size(); idx++) {
                    File cpEntry = validCp.get(idx);
                    if (cpEntry.isFile()) {
                        try {
                            File snapFile = resolveRegularFileSnapshotPath(
                                cpEntry, localSnapDir, gSnap, mutableRoots);
                            if (snapFile.isFile()) {
                                snapArr[idx] = snapFile;
                                snapHits.incrementAndGet();
                                continue;
                            }
                        } catch (Throwable ignored) {}
                    }
                    slowIndices.add(idx);
                }
                if (slowIndices.size() == 1) {
                    int idx = slowIndices.get(0);
                    try {
                        snapArr[idx] = getOrCreateClasspathSnapshot(
                            svc, validCp.get(idx), localSnapDir, gSnap, mutableRoots, snapHits, snapMisses);
                    } catch (Throwable ignored) {}
                } else if (slowIndices.size() > 1) {
                    int threads = Math.min(Math.min(8, slowIndices.size()),
                                           Math.max(1, Runtime.getRuntime().availableProcessors()));
                    ExecutorService pool = Executors.newFixedThreadPool(threads);
                    try {
                        List<Future<?>> futs = new ArrayList<>(slowIndices.size());
                        for (int idx : slowIndices) {
                            futs.add(pool.submit(() -> {
                                try {
                                    snapArr[idx] = getOrCreateClasspathSnapshot(
                                        svc, validCp.get(idx), localSnapDir, gSnap, mutableRoots, snapHits, snapMisses);
                                } catch (Exception ignored) {}
                            }));
                        }
                        for (Future<?> f : futs) {
                            try {
                                f.get();
                            } catch (InterruptedException ie) {
                                Thread.currentThread().interrupt();
                                break;
                            } catch (ExecutionException ee) {
                                if (ee.getCause() instanceof Error err) {
                                    throw err;
                                }
                            }
                        }
                    } finally {
                        pool.shutdown();
                        try {
                            if (!pool.awaitTermination(30, TimeUnit.SECONDS)) {
                                pool.shutdownNow();
                                pool.awaitTermination(5, TimeUnit.SECONDS);
                            }
                        } catch (InterruptedException ie) {
                            pool.shutdownNow();
                            try {
                                pool.awaitTermination(5, TimeUnit.SECONDS);
                            } catch (InterruptedException ignored) {}
                            Thread.currentThread().interrupt();
                        }
                    }
                }
                double snapMs = (System.nanoTime() - snapT0) / 1_000_000.0;
                List<File> snapFiles = new ArrayList<>(validCp.size());
                for (File sf : snapArr) if (sf != null) snapFiles.add(sf);

                File shrunkSnap = new File(workDir, "shrunk-classpath-snapshot.bin");
                ClasspathSnapshotBasedIncrementalCompilationApproachParameters icParams =
                    new ClasspathSnapshotBasedIncrementalCompilationApproachParameters(snapFiles, shrunkSnap);

                ClasspathSnapshotBasedIncrementalJvmCompilationConfiguration icCfg =
                    jvmCfg.makeClasspathSnapshotBasedIncrementalCompilationConfiguration();
                icCfg.setRootProjectDir(new File(projectRoot));
                icCfg.setBuildDir(new File(buildDir));
                // Keep IC caches on disk across restored mcj-nos runs so divergent restores never
                // observe stale in-memory IC state after a sibling build mutated ic-work/.
                icCfg.keepIncrementalCompilationCachesInMemory(false);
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
                System.err.printf(Locale.US, "SNAP_STATS=%d %d %.2f%n",
                                  snapHits.get(), snapMisses.get(), snapMs);
            }

            List<String> kargs = new ArrayList<>();
            kargs.add("-d"); kargs.add(outputDir);
            kargs.add("-module-name"); kargs.add(moduleName);
            kargs.add("-jvm-target"); kargs.add(jvmTarget);
            kargs.add("-no-stdlib");
            kargs.add("-no-reflect");
            // Emit pure StringBuilder & synthetic lambda classes so mcj's native DEX backend needs zero invokedynamic
            kargs.add("-Xstring-concat=inline");
            kargs.add("-Xlambdas=class");
            kargs.add("-Xsam-conversions=class");
            kargs.add("-Xskip-prerelease-check");
            // DO NOT ENABLE BY DEFAULT:
            // Experimental Kotlin `-Xbackend-threads` (e.g. `0` on many-core hosts) has an upstream
            // Kotlin 2.0.21 concurrency race — reproduced even with MCJ_NOS=0 on unmodified
            // `kotlin-compiler-embeddable-2.0.21.jar` — that intermittently drops 1–2
            // `JvmPropertySignature.field` entries (-3 to -7 bytes) inside `@kotlin.Metadata.d1`
            // on 0–3 of 1,702 classes in `memories` (`ConversationMergeResult`, `DefaultAppContainer`,
            // `LanguageOption`). Only forward `-Xbackend-threads` when the caller explicitly opts in
            // to a value != 1 via MCJ_K2_BACKEND_THREADS. Do NOT re-enable by default without
            // re-verifying bit-exact determinism across repeated clean builds on a newer Kotlin version.
            if (!"1".equals(backendThreads)) {
                kargs.add("-Xbackend-threads=" + backendThreads);
            }

            if (!cpList.isEmpty()) {
                kargs.add("-classpath");
                kargs.add(String.join(File.pathSeparator, cpList));
            }
            if (!friendPaths.isEmpty()) {
                kargs.add("-Xfriend-paths=" + String.join(",", friendPaths));
            }
            for (String pj : pluginJars) {
                kargs.add("-Xplugin=" + pj);
            }
            for (String po : pluginOpts) {
                kargs.add("-P");
                kargs.add(po);
            }

            CompilationResult result = service.compileJvm(pid, strategy, jvmCfg, sources, kargs);
            rc = result == CompilationResult.COMPILATION_SUCCESS ? 0 : 1;
            return rc;
        } catch (Throwable t) {
            StringWriter sw = new StringWriter();
            t.printStackTrace(new PrintWriter(sw));
            logBuf.append(sw.toString());
            rc = 2;
            return rc;
        } finally {
            if (releaseCaches && rc == 0 && service != null && pid != null) {
                // Close ZipHandler, CoreJarFileSystem, CoreJrtFileSystem, and FastJarFileSystem
                // open RandomAccessFile/MappedByteBuffer handles before mcj-nos checkpoints.
                try {
                    service.finishProjectCompilation(pid);
                } catch (Throwable ignored) {}
            }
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
