import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.net.MalformedURLException;
import java.net.URI;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.charset.StandardCharsets;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardCopyOption;
import java.security.CodeSource;
import java.security.ProtectionDomain;
import java.security.cert.Certificate;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Enumeration;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

/**
 * Cooperative mcj-nos checkpoint/restore wrapper for stock JUnit 4 and Robolectric runners.
 *
 * <p>Zero external compile-time dependencies (JDK 17 stdlib only). During checkpointing, warms
 * classes and optional warmup entrypoints, compacts heap, prints a ready marker (and optionally
 * atomically creates a ready file for {@code mcj-nos checkpoint --wait-stdin}), then blocks on
 * stdin. On {@code mcj-nos restore}, reads the target invocation from stdin, optionally layers
 * edited {@code .class}/JAR overlays via an overlay-first {@link URLClassLoader} that preserves
 * warmed JDK and test-framework class identities, sets TCCL, and invokes the target {@code main}.
 */
public final class McjNosJunitWrapper {

    private static final String DEFAULT_READY_MARKER = "MCJ_NOS_READY";
    private static final int MAX_ARGFILE_DEPTH = 16;

    private static final String[] ALWAYS_PARENT_FIRST_PREFIXES = {
        "java.",
        "jdk.",
        "sun.",
        "com.sun."
    };

    private static final String[] DEFAULT_PARENT_FIRST_PREFIXES = {
        "javax.",
        "org.junit.",
        "junit.",
        "org.hamcrest.",
        "org.robolectric.",
        "android.",
        "androidx.test."
    };

    private McjNosJunitWrapper() {}

    private static final class StartupConfig {
        String readyMarker = DEFAULT_READY_MARKER;
        String readyFile = null;
        final List<String> preloadClasses = new ArrayList<>();
        final List<String> initClasses = new ArrayList<>();
        String warmupMain = null;
        final List<String> warmupArgs = new ArrayList<>();
        final List<String> warmupJunitClasses = new ArrayList<>();
        boolean runGc = true;
        boolean help = false;
    }

    private static final class RestoreRequest {
        String mainClass = null;
        final List<String> overlays = new ArrayList<>();
        final List<String[]> props = new ArrayList<>();
        final List<String> parentFirstPrefixes = new ArrayList<>();
        final List<String> childFirstPrefixes = new ArrayList<>();
        boolean reloadMain = false;
        final List<String> targetArgs = new ArrayList<>();
    }

    public static void main(String[] args) {
        try {
            run(args);
        } catch (UsageException e) {
            System.err.println("McjNosJunitWrapper: " + e.getMessage());
            System.err.flush();
            System.exit(2);
        } catch (InvocationTargetException e) {
            Throwable cause = e.getCause() != null ? e.getCause() : e;
            cause.printStackTrace(System.err);
            System.out.flush();
            System.err.flush();
            System.exit(1);
        } catch (Throwable t) {
            t.printStackTrace(System.err);
            System.out.flush();
            System.err.flush();
            System.exit(1);
        }
    }

    private static void run(String[] args) throws Exception {
        StartupConfig cfg = parseStartupArgs(args);
        if (cfg.help) {
            printUsage();
            return;
        }

        ClassLoader baseLoader = McjNosJunitWrapper.class.getClassLoader();
        if (baseLoader == null) {
            baseLoader = ClassLoader.getSystemClassLoader();
        }

        // 1. Pre-checkpoint warmup (classes + optional warmup main / JUnit classes).
        for (String cls : cfg.preloadClasses) {
            Class.forName(normalizeClassName(cls), false, baseLoader);
        }
        for (String cls : cfg.initClasses) {
            Class.forName(normalizeClassName(cls), true, baseLoader);
        }
        if (cfg.warmupMain != null) {
            invokeMain(baseLoader, cfg.warmupMain, cfg.warmupArgs.toArray(new String[0]));
        }
        if (!cfg.warmupJunitClasses.isEmpty()) {
            runWarmupJunit(baseLoader, cfg.warmupJunitClasses);
        }

        String readyMarker = cfg.readyMarker;
        String readyFile = cfg.readyFile;
        boolean runGc = cfg.runGc;
        // Release startup config objects before pre-checkpoint GC compaction.
        cfg = null;

        if (runGc) {
            settleBeforeCheckpoint();
        }

        // 2. Signal readiness and block in SYS_read(0) for mcj-nos checkpoint capture.
        if (readyMarker != null && !readyMarker.isEmpty()) {
            System.out.println(readyMarker);
        }
        System.out.flush();
        System.err.flush();

        if (readyFile != null && !readyFile.isEmpty()) {
            createReadyFile(Paths.get(readyFile), readyMarker);
        }

        byte[] rawRequest = readAllStdin(System.in);

        // 3. Post-restore: parse stdin request, configure properties + overlay loader, run target.
        List<String> tokens = parseRestoreTokens(rawRequest);
        RestoreRequest req = parseRestoreRequest(tokens);

        for (String[] kv : req.props) {
            System.setProperty(kv[0], kv[1]);
        }

        ClassLoader execLoader = baseLoader;
        if (!req.overlays.isEmpty() || req.reloadMain) {
            URL[] urls = resolveOverlayUrls(req.overlays);
            execLoader = new OverlayClassLoader(
                urls,
                baseLoader,
                req.parentFirstPrefixes,
                req.childFirstPrefixes,
                req.reloadMain ? normalizeClassName(req.mainClass) : null
            );
        }

        Thread.currentThread().setContextClassLoader(execLoader);
        invokeMain(execLoader, req.mainClass, req.targetArgs.toArray(new String[0]));
        System.out.flush();
        System.err.flush();
    }

    private static void printUsage() {
        System.out.println(
            "Usage (checkpoint / startup):\n"
            + "  java [jvm-opts] -cp <runner.jar:framework-cp> McjNosJunitWrapper [options]\n"
            + "    --ready-file <path>       Atomically create ready file before blocking on stdin\n"
            + "    --ready-marker <str>      Stdout marker before stdin wait (default: MCJ_NOS_READY)\n"
            + "    --preload-class <fqcn>    Load class without static init (repeatable)\n"
            + "    --init-class <fqcn>       Load and initialize class (repeatable)\n"
            + "    --warmup-main <fqcn>      Invoke main(String[]) once before checkpoint\n"
            + "    --warmup-arg <arg>        Argument for --warmup-main (repeatable)\n"
            + "    --warmup-junit <fqcn>     Warm JUnitCore.runClasses(cls) without System.exit (repeatable)\n"
            + "    --no-gc                   Skip pre-checkpoint System.gc() compaction\n"
            + "\n"
            + "Restore stdin protocol (single-line tokenized, newline-delimited, NUL-delimited, or @argfile):\n"
            + "  --main <TargetMainClass> [--overlay <dir-or-jar>]... [--prop k=v]...\n"
            + "    [--parent-first-prefix <pfx>]... [--child-first-prefix <pfx>]...\n"
            + "    [--reload-main] [--] [target-args...]"
        );
    }

    private static StartupConfig parseStartupArgs(String[] args) throws UsageException {
        StartupConfig cfg = new StartupConfig();
        for (int i = 0; i < args.length; i++) {
            String a = args[i];
            if ("--help".equals(a) || "-h".equals(a)) {
                cfg.help = true;
                return cfg;
            } else if ("--no-gc".equals(a)) {
                cfg.runGc = false;
            } else if ("--ready-marker".equals(a)) {
                cfg.readyMarker = requireValue(args, ++i, "--ready-marker");
            } else if (a.startsWith("--ready-marker=")) {
                cfg.readyMarker = a.substring("--ready-marker=".length());
            } else if ("--ready-file".equals(a)) {
                cfg.readyFile = requireNonEmptyValue(args, ++i, "--ready-file");
            } else if (a.startsWith("--ready-file=")) {
                cfg.readyFile = requireNonEmpty(a.substring("--ready-file=".length()), "--ready-file");
            } else if ("--preload-class".equals(a)) {
                cfg.preloadClasses.add(requireNonEmptyValue(args, ++i, "--preload-class"));
            } else if (a.startsWith("--preload-class=")) {
                cfg.preloadClasses.add(requireNonEmpty(a.substring("--preload-class=".length()), "--preload-class"));
            } else if ("--init-class".equals(a)) {
                cfg.initClasses.add(requireNonEmptyValue(args, ++i, "--init-class"));
            } else if (a.startsWith("--init-class=")) {
                cfg.initClasses.add(requireNonEmpty(a.substring("--init-class=".length()), "--init-class"));
            } else if ("--warmup-main".equals(a)) {
                cfg.warmupMain = requireNonEmptyValue(args, ++i, "--warmup-main");
            } else if (a.startsWith("--warmup-main=")) {
                cfg.warmupMain = requireNonEmpty(a.substring("--warmup-main=".length()), "--warmup-main");
            } else if ("--warmup-arg".equals(a)) {
                cfg.warmupArgs.add(requireValue(args, ++i, "--warmup-arg"));
            } else if (a.startsWith("--warmup-arg=")) {
                cfg.warmupArgs.add(a.substring("--warmup-arg=".length()));
            } else if ("--warmup-junit".equals(a)) {
                cfg.warmupJunitClasses.add(requireNonEmptyValue(args, ++i, "--warmup-junit"));
            } else if (a.startsWith("--warmup-junit=")) {
                cfg.warmupJunitClasses.add(requireNonEmpty(a.substring("--warmup-junit=".length()), "--warmup-junit"));
            } else {
                throw new UsageException("unknown startup option: " + a);
            }
        }
        if (cfg.warmupMain == null && !cfg.warmupArgs.isEmpty()) {
            throw new UsageException("--warmup-arg requires --warmup-main");
        }
        return cfg;
    }

    private static void runWarmupJunit(ClassLoader loader, List<String> classNames) throws Exception {
        Class<?> junitCore = Class.forName("org.junit.runner.JUnitCore", true, loader);
        Method runClasses = junitCore.getMethod("runClasses", Class[].class);
        Class<?>[] classes = new Class<?>[classNames.size()];
        for (int i = 0; i < classNames.size(); i++) {
            classes[i] = Class.forName(normalizeClassName(classNames.get(i)), true, loader);
        }
        Object result = runClasses.invoke(null, (Object) classes);
        if (result != null) {
            Method wasSuccessful = result.getClass().getMethod("wasSuccessful");
            Object ok = wasSuccessful.invoke(result);
            if (Boolean.FALSE.equals(ok)) {
                throw new IllegalStateException("warmup JUnit run failed for " + classNames);
            }
        }
    }

    private static void settleBeforeCheckpoint() throws InterruptedException {
        Runtime rt = Runtime.getRuntime();
        long prevTotal = rt.totalMemory();
        for (int i = 0; i < 3; i++) {
            System.gc();
            Thread.sleep(30);
            long curTotal = rt.totalMemory();
            if (i >= 1 && prevTotal - curTotal < (16L << 20)) {
                break;
            }
            prevTotal = curTotal;
        }
        Thread.sleep(20);
    }

    private static void createReadyFile(Path readyFile, String marker) throws IOException {
        Path abs = readyFile.toAbsolutePath().normalize();
        Path parent = abs.getParent();
        if (parent != null) {
            Files.createDirectories(parent);
        }
        String content = (marker != null && !marker.isEmpty() ? marker : DEFAULT_READY_MARKER) + "\n";
        Path tmp = abs.resolveSibling(abs.getFileName().toString() + ".tmp");
        Files.writeString(tmp, content, StandardCharsets.UTF_8);
        try {
            Files.move(tmp, abs, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
        } catch (AtomicMoveNotSupportedException ignored) {
            Files.move(tmp, abs, StandardCopyOption.REPLACE_EXISTING);
        }
    }

    private static byte[] readAllStdin(InputStream in) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream(512);
        byte[] buf = new byte[4096];
        int n;
        while ((n = in.read(buf)) != -1) {
            out.write(buf, 0, n);
        }
        return out.toByteArray();
    }

    private static List<String> parseRestoreTokens(byte[] raw) throws IOException, UsageException {
        if (raw.length == 0) {
            throw new UsageException("empty restore request on stdin");
        }
        List<String> initial = parsePayloadBytes(raw);
        if (initial.isEmpty()) {
            throw new UsageException("empty restore request on stdin");
        }
        return expandArgfiles(initial, 0);
    }

    private static List<String> parsePayloadBytes(byte[] raw) throws UsageException {
        // 1. NUL-delimited verbatim arguments.
        for (byte b : raw) {
            if (b == 0) {
                return splitNul(raw);
            }
        }

        String text = new String(raw, StandardCharsets.UTF_8);
        if (text.indexOf('\n') >= 0) {
            List<String> lines = splitLines(text);
            if (!lines.isEmpty() && "--lines".equals(lines.get(0))) {
                return new ArrayList<>(lines.subList(1, lines.size()));
            }
            if (looksLikeLinePerArg(lines)) {
                return lines;
            }
        }
        return tokenizeShell(text);
    }

    private static List<String> splitNul(byte[] raw) {
        List<String> out = new ArrayList<>();
        int start = 0;
        for (int i = 0; i < raw.length; i++) {
            if (raw[i] == 0) {
                out.add(new String(raw, start, i - start, StandardCharsets.UTF_8));
                start = i + 1;
            }
        }
        if (start < raw.length) {
            out.add(new String(raw, start, raw.length - start, StandardCharsets.UTF_8));
        }
        return out;
    }

    private static List<String> splitLines(String text) {
        List<String> lines = new ArrayList<>();
        int len = text.length();
        // Drop a single trailing line ending so `printf '%s\n' a b` yields [a, b].
        if (len > 0 && text.charAt(len - 1) == '\n') {
            len--;
            if (len > 0 && text.charAt(len - 1) == '\r') {
                len--;
            }
        }
        int start = 0;
        for (int i = 0; i < len; i++) {
            if (text.charAt(i) == '\n') {
                int end = (i > start && text.charAt(i - 1) == '\r') ? i - 1 : i;
                lines.add(text.substring(start, end));
                start = i + 1;
            }
        }
        if (len > 0 || !lines.isEmpty()) {
            int end = (len > start && text.charAt(len - 1) == '\r') ? len - 1 : len;
            lines.add(text.substring(start, end));
        }
        return lines;
    }

    private static boolean isBareRestoreFlag(String s) {
        return "--main".equals(s)
            || "--overlay".equals(s)
            || "--prop".equals(s)
            || "--parent-first-prefix".equals(s)
            || "--child-first-prefix".equals(s)
            || "--reload-main".equals(s)
            || "--".equals(s);
    }

    private static boolean startsWithFlagAndSpace(String s) {
        return s.startsWith("--main ") || s.startsWith("--main\t")
            || s.startsWith("--overlay ") || s.startsWith("--overlay\t")
            || s.startsWith("--prop ") || s.startsWith("--prop\t")
            || s.startsWith("--parent-first-prefix ") || s.startsWith("--parent-first-prefix\t")
            || s.startsWith("--child-first-prefix ") || s.startsWith("--child-first-prefix\t")
            || s.startsWith("--reload-main ") || s.startsWith("--reload-main\t")
            || s.startsWith("-- ") || s.startsWith("--\t");
    }

    private static boolean looksLikeLinePerArg(List<String> lines) {
        if (lines.size() < 2) return false;
        String first = lines.get(0);
        if (!isBareRestoreFlag(first)) return false;
        for (String line : lines) {
            if ("--".equals(line)) break;
            if (line.isEmpty() || startsWithFlagAndSpace(line)) return false;
        }
        return true;
    }

    private static List<String> tokenizeShell(String text) throws UsageException {
        List<String> tokens = new ArrayList<>();
        StringBuilder cur = new StringBuilder();
        boolean inToken = false;
        int len = text.length();
        int i = 0;
        while (i < len) {
            char c = text.charAt(i);
            if (Character.isWhitespace(c)) {
                if (inToken) {
                    tokens.add(cur.toString());
                    cur.setLength(0);
                    inToken = false;
                }
                i++;
            } else if (c == '\'') {
                inToken = true;
                i++;
                boolean closed = false;
                while (i < len) {
                    char q = text.charAt(i++);
                    if (q == '\'') {
                        closed = true;
                        break;
                    }
                    cur.append(q);
                }
                if (!closed) {
                    throw new UsageException("unterminated single quote in restore request");
                }
            } else if (c == '"') {
                inToken = true;
                i++;
                boolean closed = false;
                while (i < len) {
                    char q = text.charAt(i++);
                    if (q == '"') {
                        closed = true;
                        break;
                    }
                    if (q == '\\') {
                        if (i >= len) {
                            throw new UsageException("unterminated escape in double-quoted string");
                        }
                        char esc = text.charAt(i++);
                        switch (esc) {
                            case '"': cur.append('"'); break;
                            case '\\': cur.append('\\'); break;
                            case 'n': cur.append('\n'); break;
                            case 'r': cur.append('\r'); break;
                            case 't': cur.append('\t'); break;
                            default:
                                cur.append('\\').append(esc);
                                break;
                        }
                    } else {
                        cur.append(q);
                    }
                }
                if (!closed) {
                    throw new UsageException("unterminated double quote in restore request");
                }
            } else if (c == '\\') {
                inToken = true;
                i++;
                if (i >= len) {
                    throw new UsageException("trailing backslash in restore request");
                }
                cur.append(text.charAt(i++));
            } else {
                inToken = true;
                cur.append(c);
                i++;
            }
        }
        if (inToken) {
            tokens.add(cur.toString());
        }
        return tokens;
    }

    private static List<String> expandArgfiles(List<String> tokens, int depth)
            throws IOException, UsageException {
        if (depth > MAX_ARGFILE_DEPTH) {
            throw new UsageException("@argfile nesting depth exceeded " + MAX_ARGFILE_DEPTH);
        }
        List<String> out = new ArrayList<>(tokens.size());
        boolean pastSeparator = false;
        for (String tok : tokens) {
            if (pastSeparator) {
                out.add(tok);
                continue;
            }
            if ("--".equals(tok)) {
                pastSeparator = true;
                out.add(tok);
                continue;
            }
            if (tok.startsWith("@@")) {
                out.add(tok.substring(1));
                continue;
            }
            if (tok.length() > 1 && tok.charAt(0) == '@') {
                Path p = Paths.get(tok.substring(1));
                if (!Files.isRegularFile(p)) {
                    throw new UsageException("@argfile not found: " + p);
                }
                byte[] bytes = Files.readAllBytes(p);
                List<String> nested = expandArgfiles(parsePayloadBytes(bytes), depth + 1);
                for (String n : nested) {
                    if ("--".equals(n)) pastSeparator = true;
                    out.add(n);
                }
                continue;
            }
            out.add(tok);
        }
        return out;
    }

    private static RestoreRequest parseRestoreRequest(List<String> tokens) throws UsageException {
        RestoreRequest req = new RestoreRequest();
        int i = 0;
        int n = tokens.size();
        while (i < n) {
            String a = tokens.get(i);
            if ("--".equals(a)) {
                i++;
                while (i < n) req.targetArgs.add(tokens.get(i++));
                break;
            } else if ("--main".equals(a)) {
                req.mainClass = requireNonEmptyListValue(tokens, ++i, "--main");
                i++;
            } else if (a.startsWith("--main=")) {
                req.mainClass = requireNonEmpty(a.substring("--main=".length()), "--main");
                i++;
            } else if ("--overlay".equals(a)) {
                req.overlays.add(requireNonEmptyListValue(tokens, ++i, "--overlay"));
                i++;
            } else if (a.startsWith("--overlay=")) {
                req.overlays.add(requireNonEmpty(a.substring("--overlay=".length()), "--overlay"));
                i++;
            } else if ("--prop".equals(a)) {
                req.props.add(parseProp(requireNonEmptyListValue(tokens, ++i, "--prop")));
                i++;
            } else if (a.startsWith("--prop=")) {
                req.props.add(parseProp(requireNonEmpty(a.substring("--prop=".length()), "--prop")));
                i++;
            } else if ("--parent-first-prefix".equals(a)) {
                req.parentFirstPrefixes.add(requireNonEmptyListValue(tokens, ++i, "--parent-first-prefix"));
                i++;
            } else if (a.startsWith("--parent-first-prefix=")) {
                req.parentFirstPrefixes.add(
                    requireNonEmpty(a.substring("--parent-first-prefix=".length()), "--parent-first-prefix")
                );
                i++;
            } else if ("--child-first-prefix".equals(a)) {
                req.childFirstPrefixes.add(requireNonEmptyListValue(tokens, ++i, "--child-first-prefix"));
                i++;
            } else if (a.startsWith("--child-first-prefix=")) {
                req.childFirstPrefixes.add(
                    requireNonEmpty(a.substring("--child-first-prefix=".length()), "--child-first-prefix")
                );
                i++;
            } else if ("--reload-main".equals(a)) {
                req.reloadMain = true;
                i++;
            } else if (a.startsWith("--")) {
                throw new UsageException("unknown restore option (use '--' before target flags): " + a);
            } else {
                while (i < n) req.targetArgs.add(tokens.get(i++));
                break;
            }
        }
        if (req.mainClass == null || req.mainClass.isEmpty()) {
            throw new UsageException("missing required --main <TargetMainClass> in restore request");
        }
        return req;
    }

    private static String[] parseProp(String spec) throws UsageException {
        int eq = spec.indexOf('=');
        if (eq <= 0) {
            throw new UsageException("invalid --prop (expected key=value): " + spec);
        }
        return new String[] { spec.substring(0, eq), spec.substring(eq + 1) };
    }

    private static URL[] resolveOverlayUrls(List<String> rawOverlays)
            throws UsageException, MalformedURLException {
        List<URL> urls = new ArrayList<>();
        for (String raw : rawOverlays) {
            File direct = new File(raw);
            if (direct.exists()) {
                urls.add(direct.toURI().toURL());
                continue;
            }
            if (raw.contains(File.pathSeparator)) {
                String[] parts = raw.split(java.util.regex.Pattern.quote(File.pathSeparator));
                for (String part : parts) {
                    if (part.isEmpty()) continue;
                    File f = new File(part);
                    if (!f.exists()) {
                        throw new UsageException("overlay path does not exist: " + part);
                    }
                    urls.add(f.toURI().toURL());
                }
            } else {
                throw new UsageException("overlay path does not exist: " + raw);
            }
        }
        return urls.toArray(new URL[0]);
    }

    private static void invokeMain(ClassLoader loader, String rawClassName, String[] targetArgs)
            throws Exception {
        String className = normalizeClassName(rawClassName);
        Class<?> cls = Class.forName(className, true, loader);
        Method mainMethod = cls.getMethod("main", String[].class);
        if (!Modifier.isStatic(mainMethod.getModifiers()) || mainMethod.getReturnType() != void.class) {
            throw new NoSuchMethodException(className + ".main(String[]) must be public static void");
        }
        if (!Modifier.isPublic(cls.getModifiers())) {
            mainMethod.setAccessible(true);
        }
        mainMethod.invoke(null, (Object) targetArgs);
    }

    private static String normalizeClassName(String name) {
        String n = name.trim();
        if (n.endsWith(".class")) {
            n = n.substring(0, n.length() - 6);
        }
        return n.replace('/', '.');
    }

    private static String requireValue(String[] args, int idx, String flag) throws UsageException {
        if (idx >= args.length) {
            throw new UsageException(flag + " requires a value");
        }
        return args[idx];
    }

    private static String requireNonEmptyValue(String[] args, int idx, String flag) throws UsageException {
        return requireNonEmpty(requireValue(args, idx, flag), flag);
    }

    private static String requireNonEmptyListValue(List<String> args, int idx, String flag) throws UsageException {
        if (idx >= args.size()) {
            throw new UsageException(flag + " requires a value");
        }
        return requireNonEmpty(args.get(idx), flag);
    }

    private static String requireNonEmpty(String val, String flag) throws UsageException {
        if (val == null || val.isEmpty()) {
            throw new UsageException(flag + " requires a non-empty value");
        }
        return val;
    }

    private static final class UsageException extends Exception {
        private static final long serialVersionUID = 1L;

        UsageException(String message) {
            super(message);
        }
    }

    /**
     * Overlay-first URLClassLoader that loads classes/resources physically present in --overlay
     * child-first while always delegating JDK and shared test-framework packages parent-first so
     * warmed annotation and runner identities never split across classloaders.
     */
    static final class OverlayClassLoader extends URLClassLoader {
        static {
            ClassLoader.registerAsParallelCapable();
        }

        private final List<String> userParentFirst;
        private final List<String> userChildFirst;
        private final String reloadMainClass;

        OverlayClassLoader(URL[] urls,
                           ClassLoader parent,
                           List<String> userParentFirst,
                           List<String> userChildFirst,
                           String reloadMainClass) {
            super(urls, parent);
            this.userParentFirst = new ArrayList<>(userParentFirst);
            this.userChildFirst = new ArrayList<>(userChildFirst);
            this.reloadMainClass = reloadMainClass;
        }

        private boolean isAlwaysParentFirst(String name) {
            for (String pfx : ALWAYS_PARENT_FIRST_PREFIXES) {
                if (name.startsWith(pfx)) return true;
            }
            return McjNosJunitWrapper.class.getName().equals(name)
                || name.startsWith(McjNosJunitWrapper.class.getName() + "$");
        }

        private static boolean matchesPrefix(String name, String prefix) {
            if (prefix.endsWith(".")) {
                return name.startsWith(prefix);
            }
            return name.equals(prefix)
                || name.startsWith(prefix + ".")
                || name.startsWith(prefix + "$");
        }

        private boolean isExplicitParentFirst(String name) {
            int bestParent = -1;
            for (String pfx : userParentFirst) {
                if (matchesPrefix(name, pfx) && pfx.length() > bestParent) {
                    bestParent = pfx.length();
                }
            }
            int bestChild = -1;
            for (String pfx : userChildFirst) {
                if (matchesPrefix(name, pfx) && pfx.length() > bestChild) {
                    bestChild = pfx.length();
                }
            }
            return bestParent >= 0 && bestParent >= bestChild;
        }

        private boolean isParentFirst(String name) {
            if (isAlwaysParentFirst(name)) return true;

            int bestParent = -1;
            for (String pfx : userParentFirst) {
                if (matchesPrefix(name, pfx) && pfx.length() > bestParent) {
                    bestParent = pfx.length();
                }
            }
            int bestChild = -1;
            for (String pfx : userChildFirst) {
                if (matchesPrefix(name, pfx) && pfx.length() > bestChild) {
                    bestChild = pfx.length();
                }
            }
            if (bestParent >= 0 || bestChild >= 0) {
                return bestParent >= bestChild;
            }

            for (String pfx : DEFAULT_PARENT_FIRST_PREFIXES) {
                if (name.startsWith(pfx)) return true;
            }
            return false;
        }

        private boolean shouldReloadMain(String name) {
            if (reloadMainClass == null) return false;
            return reloadMainClass.equals(name) || name.startsWith(reloadMainClass + "$");
        }

        private boolean isResourceParentFirst(String resourceName) {
            String normalized = resourceName.startsWith("/") ? resourceName.substring(1) : resourceName;
            if (normalized.endsWith(".class")) {
                String cls = normalized.substring(0, normalized.length() - 6).replace('/', '.');
                if (shouldReloadMain(cls) && !isAlwaysParentFirst(cls) && !isExplicitParentFirst(cls)) {
                    return false;
                }
                return isParentFirst(cls);
            }
            String dotted = normalized.replace('/', '.');
            return isParentFirst(dotted);
        }

        @Override
        protected Class<?> loadClass(String name, boolean resolve) throws ClassNotFoundException {
            synchronized (getClassLoadingLock(name)) {
                Class<?> c = findLoadedClass(name);
                if (c != null) {
                    if (resolve) resolveClass(c);
                    return c;
                }

                if (isAlwaysParentFirst(name)) {
                    return super.loadClass(name, resolve);
                }

                boolean reloadThis = shouldReloadMain(name) && !isExplicitParentFirst(name);
                if (reloadThis || !isParentFirst(name)) {
                    String res = name.replace('.', '/') + ".class";
                    if (findResource(res) != null) {
                        c = findClass(name);
                        if (resolve) resolveClass(c);
                        return c;
                    }
                    if (reloadThis) {
                        c = defineFromParentBytes(name, res);
                        if (c != null) {
                            if (resolve) resolveClass(c);
                            return c;
                        }
                    }
                }

                return super.loadClass(name, resolve);
            }
        }

        private Class<?> defineFromParentBytes(String name, String res) throws ClassNotFoundException {
            ClassLoader parent = getParent();
            if (parent == null) return null;
            URL url = parent.getResource(res);
            if (url == null) return null;
            byte[] bytes;
            try (InputStream is = url.openStream()) {
                bytes = is.readAllBytes();
            } catch (IOException e) {
                throw new ClassNotFoundException("failed reading " + name + " from " + url, e);
            }
            int dot = name.lastIndexOf('.');
            if (dot > 0) {
                String pkgName = name.substring(0, dot);
                if (getDefinedPackage(pkgName) == null) {
                    try {
                        definePackage(pkgName, null, null, null, null, null, null, null);
                    } catch (IllegalArgumentException ignored) {
                        // Defined concurrently by another thread.
                    }
                }
            }
            URL codeUrl = codeBaseFor(url, res);
            ProtectionDomain pd = (codeUrl != null)
                ? new ProtectionDomain(new CodeSource(codeUrl, (Certificate[]) null), null, this, null)
                : null;
            return defineClass(name, bytes, 0, bytes.length, pd);
        }

        private static URL codeBaseFor(URL resourceUrl, String res) {
            try {
                String s = resourceUrl.toExternalForm();
                if (s.startsWith("jar:")) {
                    int bang = s.indexOf("!/");
                    if (bang > 4) {
                        return URI.create(s.substring(4, bang)).toURL();
                    }
                }
                if (s.endsWith(res)) {
                    return URI.create(s.substring(0, s.length() - res.length())).toURL();
                }
            } catch (IllegalArgumentException | MalformedURLException ignored) {
                // Fall back to default protection domain.
            }
            return null;
        }

        @Override
        public URL getResource(String name) {
            if (!isResourceParentFirst(name)) {
                URL overlay = findResource(name);
                if (overlay != null) return overlay;
            }
            return super.getResource(name);
        }

        @Override
        public Enumeration<URL> getResources(String name) throws IOException {
            if (isResourceParentFirst(name)) {
                return super.getResources(name);
            }
            List<URL> ordered = new ArrayList<>();
            Set<String> seen = new HashSet<>();
            Enumeration<URL> local = findResources(name);
            while (local.hasMoreElements()) {
                URL u = local.nextElement();
                if (seen.add(u.toExternalForm())) {
                    ordered.add(u);
                }
            }
            ClassLoader parent = getParent();
            Enumeration<URL> parentRes = (parent != null)
                ? parent.getResources(name)
                : ClassLoader.getSystemResources(name);
            while (parentRes.hasMoreElements()) {
                URL u = parentRes.nextElement();
                if (seen.add(u.toExternalForm())) {
                    ordered.add(u);
                }
            }
            return Collections.enumeration(ordered);
        }
    }
}
