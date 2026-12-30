import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.nio.file.attribute.BasicFileAttributes;
import java.security.MessageDigest;
import java.util.*;
import java.util.concurrent.ThreadLocalRandom;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.stream.IntStream;

import org.jetbrains.kotlin.buildtools.api.*;
import org.jetbrains.kotlin.buildtools.api.jvm.*;

/**
 * McjKotlinRunner — One-shot (and mcj-nos zygote-restored) Kotlin K2 + Compose + Serialization
 * incremental compiler runner.
 *
 * Uses disk-backed global (for immutable external JARs) and project-local (for mutable dirs/JARs)
 * classpath snapshots plus incremental compilation caches under `build_dir`, and exits immediately
 * upon completion (no persistent background daemon or sockets).
 */
public final class McjKotlinRunner {
    public static void main(String[] args) {
        try {
            if (args.length == 3 && "--nos-warmup".equals(args[0])) {
                runNosWarmup(Paths.get(args[1]), Paths.get(args[2]));
                runFromStream(System.in);
                return;
            }
            if (args.length >= 1) {
                try (InputStream fis = new FileInputStream(args[0])) {
                    runFromStream(fis);
                }
            } else {
                runFromStream(System.in);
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

    private static void runFromStream(InputStream reqStream) throws IOException {
        Map<String, List<String>> req = readRequest(reqStream);
        if (req.isEmpty()) {
            System.exit(2);
        }

        long t0 = System.nanoTime();
        StringBuilder logBuf = new StringBuilder();
        int exitCode = runCompile(req, logBuf);
        double ms = (System.nanoTime() - t0) / 1_000_000.0;

        PrintWriter out = new PrintWriter(new OutputStreamWriter(System.out, StandardCharsets.UTF_8), true);
        out.println("EXIT=" + exitCode);
        out.printf(Locale.US, "MS=%.2f%n", ms);
        String logs = logBuf.toString();
        if (!logs.isEmpty()) {
            for (String l : logs.split("\n")) {
                out.println("LOG=" + l);
            }
        }
        out.println("END");
        out.flush();
        System.exit(exitCode);
    }

    /**
     * Warm up Kotlin K2 + plugins in an isolated temporary scratch directory without touching
     * System.in or ProcessHandle.current(), delete the scratch dir, GC/settle, then atomically
     * create readyFile before the caller blocks in runFromStream(System.in) for mcj-nos checkpoint.
     *
     * Supports two modes:
     *   - default ("synthetic"): adaptive 3..12 runs (stops after 2 consecutive runs within 5%)
     *     on a tiny 4-line NosWarmup.kt (project-agnostic, shareable across projects).
     *   - "project" (FR-19, MCJ_NOS_PROJECT=1): copies `warmup_src` into the scratch dir and runs
     *     1 full incremental build + 2 single-file incremental edits (never touching real project
     *     outputs or ic-work).
     */
    private static void runNosWarmup(Path readyFile, Path warmupReqFile) throws Exception {
        Map<String, List<String>> tpl;
        try (InputStream fis = Files.newInputStream(warmupReqFile)) {
            tpl = readRequest(fis);
        }

        String mode = first(tpl, "warmup_mode", "synthetic");
        Path scratchDir = Files.createTempDirectory("mcj-nos-warm-");
        try {
            Path srcDir = scratchDir.resolve("src");
            Path buildDir = scratchDir.resolve("build");
            Path outDir = scratchDir.resolve("out");
            Files.createDirectories(srcDir);
            Files.createDirectories(buildDir);
            Files.createDirectories(outDir);

            Map<String, List<String>> wreq = new HashMap<>(tpl);
            wreq.put("project_id", Collections.singletonList("mcj-nos-warmup"));
            wreq.put("project_root", Collections.singletonList(scratchDir.toString()));
            wreq.put("build_dir", Collections.singletonList(buildDir.toString()));
            wreq.put("output_dir", Collections.singletonList(outDir.toString()));
            if (first(wreq, "module_name", "").isEmpty()) {
                wreq.put("module_name", Collections.singletonList("mcj_nos_warmup"));
            }
            wreq.put("incremental", Collections.singletonList("1"));
            wreq.put("clean_cache", Collections.singletonList("0"));
            wreq.remove("mod");
            wreq.remove("rem");
            wreq.remove("warmup_src");
            wreq.remove("warmup_mode");
            wreq.remove("warmup_orig_root");
            wreq.remove("warmup_mutable_cp");

            // FR-20: stage mutable classpath & friend entries (e.g. R.jar, java-classes/,
            // main classes) inside scratchDir/warm-cp/ so the checkpointed JVM holds zero
            // open FDs or mmaps into the project build dir and never pollutes global cp-snaps/.
            Set<String> mutableCp = new HashSet<>(all(tpl, "warmup_mutable_cp"));
            if (!mutableCp.isEmpty()) {
                Path warmCpDir = scratchDir.resolve("warm-cp");
                Files.createDirectories(warmCpDir);
                Map<String, String> stagedMap = new HashMap<>();
                int[] stageIdx = {0};
                List<String> origCp = all(tpl, "cp");
                if (!origCp.isEmpty()) {
                    List<String> rewritten = new ArrayList<>(origCp.size());
                    for (String c : origCp) {
                        rewritten.add(mutableCp.contains(c)
                            ? stageWarmupEntry(c, warmCpDir, stagedMap, stageIdx) : c);
                    }
                    wreq.put("cp", rewritten);
                }
                List<String> origFriends = all(tpl, "friend");
                if (!origFriends.isEmpty()) {
                    List<String> rewritten = new ArrayList<>(origFriends.size());
                    for (String f : origFriends) {
                        rewritten.add(mutableCp.contains(f)
                            ? stageWarmupEntry(f, warmCpDir, stagedMap, stageIdx) : f);
                    }
                    wreq.put("friend", rewritten);
                }
            }

            int runs = 0;
            double lastMs = 0.0;

            if ("project".equals(mode) && !all(tpl, "warmup_src").isEmpty()) {
                String origRootStr = first(tpl, "warmup_orig_root", "");
                Path origRoot = origRootStr.isEmpty() ? null : toCanonicalPath(new File(origRootStr));
                List<String> origSources = all(tpl, "warmup_src");
                List<String> copiedSources = new ArrayList<>(origSources.size());
                Path editTarget = null;
                long editTargetScore = -1L;

                int extIdx = 0;
                for (String s : origSources) {
                    Path sp = Paths.get(s);
                    if (!Files.isRegularFile(sp)) continue;
                    Path cpCanon = toCanonicalPath(sp.toFile());
                    Path dst;
                    if (origRoot != null && cpCanon.startsWith(origRoot)) {
                        dst = srcDir.resolve(origRoot.relativize(cpCanon));
                    } else {
                        dst = srcDir.resolve("_ext").resolve(Integer.toString(extIdx++)).resolve(sp.getFileName());
                    }
                    Path dp = dst.getParent();
                    if (dp != null) Files.createDirectories(dp);
                    byte[] bytes = Files.readAllBytes(sp);
                    Files.write(dst, bytes);
                    copiedSources.add(dst.toString());

                    if (dst.getFileName().toString().endsWith(".kt")) {
                        // Prefer a mid/large .kt file (boosting @Composable files so Compose IC is JIT-warmed)
                        String text = new String(bytes, StandardCharsets.UTF_8);
                        long score = bytes.length + (text.contains("@Composable") ? 1_000_000L : 0L);
                        if (score > editTargetScore) {
                            editTargetScore = score;
                            editTarget = dst;
                        }
                    }
                }

                if (copiedSources.isEmpty() || editTarget == null) {
                    throw new IllegalStateException("No readable .kt sources for project warmup");
                }
                wreq.put("src", copiedSources);

                // 1 full build + 2 single-file incremental edits on the scratch copy
                final int totalRuns = 3;
                for (int iter = 1; iter <= totalRuns; iter++) {
                    if (iter == 1) {
                        wreq.put("clean_cache", Collections.singletonList("1"));
                        wreq.put("cp_unchanged", Collections.singletonList("0"));
                        wreq.remove("mod");
                    } else {
                        wreq.put("clean_cache", Collections.singletonList("0"));
                        wreq.put("cp_unchanged", Collections.singletonList("1"));
                        Files.writeString(editTarget, "\n// mcj-nos-warmup-iter-" + iter + "\n",
                                          StandardCharsets.UTF_8, StandardOpenOption.APPEND);
                        wreq.put("mod", Collections.singletonList(editTarget.toString()));
                    }
                    long t0 = System.nanoTime();
                    StringBuilder wlog = new StringBuilder();
                    int rc = runCompile(wreq, wlog);
                    lastMs = (System.nanoTime() - t0) / 1_000_000.0;
                    runs = iter;
                    if (rc != 0) {
                        System.err.println("NOS_WARMUP_ERR exit=" + rc);
                        if (wlog.length() > 0) System.err.print(wlog);
                        System.err.flush();
                        System.exit(rc);
                    }
                }
            } else {
                wreq.remove("friend");
                Path srcFile = srcDir.resolve("NosWarmup.kt");
                wreq.put("src", Collections.singletonList(srcFile.toString()));

                final int minRuns = 3;
                final int maxRuns = 12;
                int stableCount = 0;
                double prevMs = -1.0;
                for (int iter = 1; iter <= maxRuns; iter++) {
                    String ktSrc = "package mcj.nos.warmup\n"
                        + "class NosWarmup {\n"
                        + "    fun value(): Int = " + iter + "\n"
                        + "}\n";
                    Files.writeString(srcFile, ktSrc, StandardCharsets.UTF_8);
                    wreq.put("cp_unchanged", Collections.singletonList(iter == 1 ? "0" : "1"));
                    if (iter > 1) {
                        wreq.put("mod", Collections.singletonList(srcFile.toString()));
                    }
                    long t0 = System.nanoTime();
                    StringBuilder wlog = new StringBuilder();
                    int rc = runCompile(wreq, wlog);
                    lastMs = (System.nanoTime() - t0) / 1_000_000.0;
                    runs = iter;
                    if (rc != 0) {
                        System.err.println("NOS_WARMUP_ERR exit=" + rc);
                        if (wlog.length() > 0) System.err.print(wlog);
                        System.err.flush();
                        System.exit(rc);
                    }
                    if (prevMs > 0.0 && Math.abs(lastMs - prevMs) <= prevMs * 0.05) {
                        stableCount++;
                    } else {
                        stableCount = 0;
                    }
                    prevMs = lastMs;
                    if (iter >= minRuns && stableCount >= 2) break;
                }
            }
            System.err.printf(Locale.US, "NOS_WARMUP=%d %.2f%n", runs, lastMs);
        } finally {
            deleteRecursive(scratchDir.toFile());
        }

        // Compact/reclaim transient warm-up heap and give Cleaners a chance to close any
        // ZipFile FDs/mmaps before mcj-nos checkpoints the process.
        System.gc();
        Thread.sleep(50);
        System.gc();
        Thread.sleep(50);
        System.out.flush();
        System.err.flush();

        Path parent = readyFile.getParent();
        if (parent != null) Files.createDirectories(parent);
        Path readyTmp = readyFile.resolveSibling(readyFile.getFileName().toString() + ".tmp");
        Files.writeString(readyTmp, "READY\n", StandardCharsets.UTF_8);
        Files.move(readyTmp, readyFile, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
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

    private static File getOrCreateClasspathSnapshot(
            CompilationService service,
            File cpEntry,
            File localSnapDir,
            File globalSnapDir,
            List<Path> mutableRoots,
            AtomicInteger hits,
            AtomicInteger misses) throws Exception {
        MessageDigest md = MessageDigest.getInstance("SHA-1");
        File targetDir = localSnapDir;
        if (cpEntry.isDirectory()) {
            // Directory mtime/length do not change when nested .class files are rewritten;
            // hash sorted relative paths and file contents so ABI edits never hit stale snapshots.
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
        } else {
            Path canon = toCanonicalPath(cpEntry);
            if (globalSnapDir != null && cpEntry.getName().endsWith(".jar") && !isUnderAny(canon, mutableRoots)) {
                targetDir = globalSnapDir;
            }
            String key = canon.toString() + "|" + cpEntry.length() + "|" + cpEntry.lastModified();
            md.update(key.getBytes(StandardCharsets.UTF_8));
        }
        byte[] digest = md.digest();
        StringBuilder hex = new StringBuilder(digest.length * 2);
        for (byte b : digest) hex.append(String.format("%02x", b));
        File snapFile = new File(targetDir, hex + ".snap");
        if (snapFile.isFile()) {
            hits.incrementAndGet();
            return snapFile;
        }
        misses.incrementAndGet();
        ClasspathEntrySnapshot snap = service.calculateClasspathSnapshot(
            cpEntry, ClassSnapshotGranularity.CLASS_MEMBER_LEVEL);
        long rnd = ThreadLocalRandom.current().nextLong();
        File tmpFile = new File(targetDir, hex + ".snap.tmp." + Long.toUnsignedString(rnd, 36));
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

    private static int runCompile(Map<String, List<String>> req, StringBuilder logBuf) {
        try {
            CompilationService service = CompilationService.loadImplementation(McjKotlinRunner.class.getClassLoader());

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

            ProjectId.ProjectUUID pid = new ProjectId.ProjectUUID(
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
                final File gSnap = globalSnapDir;
                final AtomicInteger snapHits = new AtomicInteger(0);
                final AtomicInteger snapMisses = new AtomicInteger(0);
                long snapT0 = System.nanoTime();
                File[] snapArr = new File[validCp.size()];
                IntStream.range(0, validCp.size()).parallel().forEach(idx -> {
                    try {
                        snapArr[idx] = getOrCreateClasspathSnapshot(
                            service, validCp.get(idx), localSnapDir, gSnap, mutableRoots, snapHits, snapMisses);
                    } catch (Throwable ignored) {}
                });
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
            return result == CompilationResult.COMPILATION_SUCCESS ? 0 : 1;
        } catch (Throwable t) {
            StringWriter sw = new StringWriter();
            t.printStackTrace(new PrintWriter(sw));
            logBuf.append(sw.toString());
            return 2;
        }
    }

    private static String stageWarmupEntry(String origPath, Path warmCpDir,
                                           Map<String, String> stagedMap, int[] stageIdx) throws IOException {
        String existing = stagedMap.get(origPath);
        if (existing != null) return existing;
        Path src = Paths.get(origPath);
        if (!Files.exists(src)) return origPath;
        String base = src.getFileName() != null ? src.getFileName().toString() : "entry";
        Path dst = warmCpDir.resolve((stageIdx[0]++) + "-" + base);
        copyEntry(src, dst);
        String dstStr = dst.toString();
        stagedMap.put(origPath, dstStr);
        return dstStr;
    }

    private static void copyEntry(Path src, Path dst) throws IOException {
        if (!Files.isDirectory(src)) {
            Path parent = dst.getParent();
            if (parent != null) Files.createDirectories(parent);
            Files.copy(src, dst, StandardCopyOption.REPLACE_EXISTING);
            return;
        }
        Files.createDirectories(dst);
        Files.walkFileTree(src, new SimpleFileVisitor<Path>() {
            @Override
            public FileVisitResult preVisitDirectory(Path dir, BasicFileAttributes attrs) throws IOException {
                Files.createDirectories(dst.resolve(src.relativize(dir)));
                return FileVisitResult.CONTINUE;
            }
            @Override
            public FileVisitResult visitFile(Path file, BasicFileAttributes attrs) throws IOException {
                Files.copy(file, dst.resolve(src.relativize(file)), StandardCopyOption.REPLACE_EXISTING);
                return FileVisitResult.CONTINUE;
            }
        });
    }

    private static void deleteRecursive(File f) {
        if (f.isDirectory()) {
            File[] kids = f.listFiles();
            if (kids != null) for (File k : kids) deleteRecursive(k);
        }
        f.delete();
    }
}
