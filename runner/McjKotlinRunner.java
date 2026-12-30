import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.security.MessageDigest;
import java.util.*;

import org.jetbrains.kotlin.buildtools.api.*;
import org.jetbrains.kotlin.buildtools.api.jvm.*;

/**
 * McjKotlinRunner — One-shot Kotlin K2 + Compose + Serialization incremental compiler runner.
 *
 * Invoked directly by `mcj` only when `.kt` sources requiring K2/Compose/Serialization plugins
 * have changed. Uses disk-backed classpath snapshots and incremental compilation caches under
 * `build_dir` and exits immediately upon completion (no persistent background daemon or sockets).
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
     */
    private static void runNosWarmup(Path readyFile, Path warmupReqFile) throws Exception {
        Map<String, List<String>> tpl;
        try (InputStream fis = Files.newInputStream(warmupReqFile)) {
            tpl = readRequest(fis);
        }

        Path scratchDir = Files.createTempDirectory("mcj-nos-warm-");
        try {
            Path srcDir = scratchDir.resolve("src");
            Path buildDir = scratchDir.resolve("build");
            Path outDir = scratchDir.resolve("out");
            Files.createDirectories(srcDir);
            Files.createDirectories(buildDir);
            Files.createDirectories(outDir);
            Path srcFile = srcDir.resolve("NosWarmup.kt");

            Map<String, List<String>> wreq = new HashMap<>(tpl);
            wreq.put("project_id", Collections.singletonList("mcj-nos-warmup"));
            wreq.put("project_root", Collections.singletonList(scratchDir.toString()));
            wreq.put("build_dir", Collections.singletonList(buildDir.toString()));
            wreq.put("output_dir", Collections.singletonList(outDir.toString()));
            wreq.put("module_name", Collections.singletonList("mcj_nos_warmup"));
            wreq.put("incremental", Collections.singletonList("1"));
            wreq.put("clean_cache", Collections.singletonList("0"));
            wreq.put("src", Collections.singletonList(srcFile.toString()));
            wreq.remove("mod");
            wreq.remove("rem");
            wreq.remove("friend");

            final int minRuns = 3;
            final int maxRuns = 12;
            int stableCount = 0;
            double prevMs = -1.0;
            double lastMs = 0.0;
            int runs = 0;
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
            System.err.printf(Locale.US, "NOS_WARMUP=%d %.2f%n", runs, lastMs);
        } finally {
            deleteRecursive(scratchDir.toFile());
        }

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

    private static File getOrCreateClasspathSnapshot(CompilationService service, File cpEntry, File snapDir) throws Exception {
        MessageDigest md = MessageDigest.getInstance("SHA-1");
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
            String key = cpEntry.getAbsolutePath() + "|" + cpEntry.length() + "|" + cpEntry.lastModified();
            md.update(key.getBytes(StandardCharsets.UTF_8));
        }
        byte[] digest = md.digest();
        StringBuilder hex = new StringBuilder();
        for (int i = 0; i < 8; i++) hex.append(String.format("%02x", digest[i]));
        File snapFile = new File(snapDir, hex + ".snap");
        if (!snapFile.isFile()) {
            ClasspathEntrySnapshot snap = service.calculateClasspathSnapshot(cpEntry, ClassSnapshotGranularity.CLASS_MEMBER_LEVEL);
            snap.saveSnapshot(snapFile);
        }
        return snapFile;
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
            File snapDir = new File(buildDir, "cp-snaps");
            snapDir.mkdirs();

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
                File[] snapArr = new File[validCp.size()];
                validCp.parallelStream().forEach(f -> {
                    try {
                        File sf = getOrCreateClasspathSnapshot(service, f, snapDir);
                        int idx = validCp.indexOf(f);
                        if (idx >= 0) snapArr[idx] = sf;
                    } catch (Throwable ignored) {}
                });
                List<File> snapFiles = new ArrayList<>(validCp.size());
                for (File sf : snapArr) if (sf != null) snapFiles.add(sf);

                File shrunkSnap = new File(workDir, "shrunk-classpath-snapshot.bin");
                ClasspathSnapshotBasedIncrementalCompilationApproachParameters icParams =
                    new ClasspathSnapshotBasedIncrementalCompilationApproachParameters(snapFiles, shrunkSnap);

                ClasspathSnapshotBasedIncrementalJvmCompilationConfiguration icCfg =
                    jvmCfg.makeClasspathSnapshotBasedIncrementalCompilationConfiguration();
                icCfg.setRootProjectDir(new File(projectRoot));
                icCfg.setBuildDir(new File(buildDir));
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

    private static void deleteRecursive(File f) {
        if (f.isDirectory()) {
            File[] kids = f.listFiles();
            if (kids != null) for (File k : kids) deleteRecursive(k);
        }
        f.delete();
    }
}
