import com.google.common.base.Supplier;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.turbine.binder.Binder;
import com.google.turbine.binder.ClassPath;
import com.google.turbine.binder.JimageClassBinder;
import com.google.turbine.binder.Processing;
import com.google.turbine.binder.bound.ModuleInfo;
import com.google.turbine.binder.bound.SourceTypeBoundClass;
import com.google.turbine.binder.bytecode.BytecodeBinder;
import com.google.turbine.binder.bytecode.BytecodeBoundClass;
import com.google.turbine.binder.env.Env;
import com.google.turbine.binder.env.SimpleEnv;
import com.google.turbine.binder.lookup.LookupKey;
import com.google.turbine.binder.lookup.LookupResult;
import com.google.turbine.binder.lookup.PackageScope;
import com.google.turbine.binder.lookup.Scope;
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
import com.google.turbine.proto.DepsProto;
import com.google.turbine.proto.ManifestProto;
import com.google.turbine.tree.Tree;
import java.io.BufferedOutputStream;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.PrintStream;
import java.net.URLClassLoader;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.attribute.BasicFileAttributes;
import java.nio.file.attribute.FileTime;
import java.time.LocalDateTime;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.Enumeration;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.OptionalInt;
import java.util.Set;
import java.util.jar.Attributes;
import java.util.jar.JarEntry;
import java.util.jar.JarOutputStream;
import java.util.jar.Manifest;
import java.util.zip.CRC32;
import java.util.zip.DataFormatException;
import java.util.zip.Inflater;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

import static java.nio.charset.StandardCharsets.UTF_8;

/**
 * Persistent turbine worker speaking the mcj-nos pool binary frame protocol (see src/nos/README.md).
 *
 * <p>Intended to be AOT-compiled with {@code mcj aot} (or run on a JDK 21+ JVM) alongside
 * {@code turbine.jar} (classfile v65 / Java 21; compile with {@code javac --release 21}).
 *
 * <p>Caches parsed {@code ct.sym} releases and raw compressed {@code --classpath} /
 * {@code --bootclasspath} JAR bytes keyed on {@code (fileKey, mtime_ns, size)} (falling back to
 * {@code (realPath, mtime_ns, size)}). Archives are read in full and closed immediately so zero
 * {@code .jar} or {@code ct.sym} file descriptors remain open while idle.
 *
 * <p>With {@code --cache-asts} (opt-in), also caches immutable parsed {@link Tree.CompUnit} ASTs
 * for {@code --sources} and {@code --source_jars} in a bounded LRU ({@code --ast-cache-max-mb},
 * default 64 MiB), keyed on path, {@code (fileKey, mtime_ns, size)}, and charset while always
 * re-running binding and lowering across every unit.
 */
public final class McjNosTurbineWorker {
    private static final int MAX_FRAME = 64 << 20;
    private static final int IO_BUFFER_SIZE = 65536;
    private static final int MAX_PARAM_DEPTH = 32;
    private static final int MAX_CTSYM_RELEASES = 4;
    private static final String TRANSITIVE_PREFIX = "META-INF/TRANSITIVE/";
    private static final String TRANSITIVE_SUFFIX = ".turbine";
    private static final String MANIFEST_DIR = "META-INF/";
    private static final String MANIFEST_NAME = "META-INF/MANIFEST.MF";
    private static final Attributes.Name CREATED_BY = new Attributes.Name("Created-By");
    private static final Attributes.Name TARGET_LABEL = new Attributes.Name("Target-Label");
    private static final Attributes.Name INJECTING_RULE_KIND = new Attributes.Name("Injecting-Rule-Kind");
    private static final Attributes.Name ORIGINAL_JAR_PATH = new Attributes.Name("Original-Jar-Path");
    private static final LocalDateTime DEFAULT_TIMESTAMP = LocalDateTime.of(2010, 1, 1, 0, 0, 0);
    private static final String USAGE_EXCEPTION = "com.google.turbine.main.UsageException";

    private final boolean cacheEnabled;
    private final boolean astCacheEnabled;
    private final JarCache jarCache;
    private final AstCache astCache;
    private final CtSymCache ctSymCache = new CtSymCache();

    private McjNosTurbineWorker(boolean cacheEnabled, long cacheMaxBytes,
                                boolean astCacheEnabled, long astCacheMaxBytes) {
        this.cacheEnabled = cacheEnabled;
        this.astCacheEnabled = astCacheEnabled;
        this.jarCache = new JarCache(cacheMaxBytes);
        this.astCache = astCacheEnabled ? new AstCache(astCacheMaxBytes) : null;
    }

    // ---- File identity & LRU caches ----

    private static final class Stamp {
        final Object key;
        final FileTime mtime;
        final long size;
        final int hash;

        Stamp(Object key, FileTime mtime, long size) {
            this.key = key;
            this.mtime = mtime;
            this.size = size;
            int h = Objects.hashCode(key);
            h = 31 * h + Objects.hashCode(mtime);
            h = 31 * h + Long.hashCode(size);
            this.hash = h;
        }

        static Stamp of(Path path, BasicFileAttributes stat) throws IOException {
            Object fk = stat.fileKey();
            Object key = fk != null ? fk : path.toRealPath();
            return new Stamp(key, stat.lastModifiedTime(), stat.size());
        }

        @Override public int hashCode() { return hash; }
        @Override public boolean equals(Object o) {
            if (this == o) return true;
            if (!(o instanceof Stamp other)) return false;
            return size == other.size
                    && Objects.equals(key, other.key)
                    && Objects.equals(mtime, other.mtime);
        }
    }

    private static final class CtSymKey {
        final Stamp stamp;
        final int release;
        final int hash;

        CtSymKey(Stamp stamp, int release) {
            this.stamp = stamp;
            this.release = release;
            this.hash = 31 * stamp.hash + release;
        }

        @Override public int hashCode() { return hash; }
        @Override public boolean equals(Object o) {
            if (this == o) return true;
            if (!(o instanceof CtSymKey other)) return false;
            return release == other.release && stamp.equals(other.stamp);
        }
    }

    private static final class EntryRef {
        final String name;
        final int dataOffset;
        final int compSize;
        final int uncompSize;
        final boolean deflated;
        final byte[] eager; // non-null only on ZipFile fallback (ZIP64 / exotic method)
        final boolean afterManifestOverride;

        EntryRef(String name, int dataOffset, int compSize, int uncompSize, boolean deflated,
                 byte[] eager, boolean afterManifestOverride) {
            this.name = name;
            this.dataOffset = dataOffset;
            this.compSize = compSize;
            this.uncompSize = uncompSize;
            this.deflated = deflated;
            this.eager = eager;
            this.afterManifestOverride = afterManifestOverride;
        }

        byte[] read(byte[] raw) throws IOException {
            if (eager != null) return eager;
            if (!deflated) {
                return Arrays.copyOfRange(raw, dataOffset, dataOffset + uncompSize);
            }
            byte[] out = new byte[uncompSize];
            if (uncompSize == 0) return out;
            Inflater inf = new Inflater(true);
            try {
                inf.setInput(raw, dataOffset, compSize);
                int pos = 0;
                while (pos < uncompSize) {
                    int n = inf.inflate(out, pos, uncompSize - pos);
                    if (n == 0) {
                        if (inf.finished()) break;
                        if (inf.needsInput()) throw new IOException("truncated deflate entry: " + name);
                        throw new IOException("deflate stalled (unsupported dictionary): " + name);
                    }
                    pos += n;
                }
                if (pos != uncompSize) throw new IOException("short deflate entry: " + name);
                return out;
            } catch (DataFormatException e) {
                throw new IOException("corrupt deflate entry: " + name, e);
            } finally {
                inf.end();
            }
        }

        Supplier<byte[]> supplier(final byte[] raw) {
            return () -> {
                try {
                    return read(raw);
                } catch (IOException e) {
                    throw new java.io.UncheckedIOException(e);
                }
            };
        }
    }

    private static final class RawZip {
        final byte[] raw; // null if loaded via ZipFile fallback
        final List<EntryRef> entries;
        final long accountedBytes;

        RawZip(byte[] raw, List<EntryRef> entries, long accountedBytes) {
            this.raw = raw;
            this.entries = entries;
            this.accountedBytes = Math.max(accountedBytes, 1L);
        }

        static RawZip load(Path path, boolean trackManifest) throws IOException {
            long fileSize = Files.size(path);
            if (fileSize <= Integer.MAX_VALUE - 8) {
                byte[] raw = Files.readAllBytes(path);
                List<EntryRef> parsed = tryParseCentralDirectory(raw, trackManifest);
                if (parsed != null) {
                    return new RawZip(raw, parsed, raw.length);
                }
            }
            return loadViaZipFile(path, trackManifest);
        }

        private static int u16(byte[] b, int off) {
            return (b[off] & 0xFF) | ((b[off + 1] & 0xFF) << 8);
        }

        private static long u32(byte[] b, int off) {
            return (b[off] & 0xFFL)
                    | ((b[off + 1] & 0xFFL) << 8)
                    | ((b[off + 2] & 0xFFL) << 16)
                    | ((b[off + 3] & 0xFFL) << 24);
        }

        private static List<EntryRef> tryParseCentralDirectory(byte[] raw, boolean trackManifest) {
            if (raw.length < 22) return null;
            int minEocd = Math.max(0, raw.length - 22 - 65535);
            int eocd = -1;
            for (int i = raw.length - 22; i >= minEocd; i--) {
                if (raw[i] == 0x50 && raw[i + 1] == 0x4b && raw[i + 2] == 0x05 && raw[i + 3] == 0x06) {
                    int commentLen = u16(raw, i + 20);
                    if (raw.length - 22 - i == commentLen) {
                        eocd = i;
                        break;
                    }
                }
            }
            if (eocd < 0) return null;
            int diskNo = u16(raw, eocd + 4);
            int cdDisk = u16(raw, eocd + 6);
            int diskEntries = u16(raw, eocd + 8);
            int totalEntries = u16(raw, eocd + 10);
            long cdSize = u32(raw, eocd + 12);
            long cdOffset = u32(raw, eocd + 16);
            if (diskNo != 0 || cdDisk != 0 || diskEntries != totalEntries
                    || totalEntries == 0xFFFF || cdSize == 0xFFFFFFFFL || cdOffset == 0xFFFFFFFFL) {
                return null;
            }
            if (cdOffset + cdSize > eocd) return null;
            List<EntryRef> out = new ArrayList<>(totalEntries);
            int pos = (int) cdOffset;
            int end = (int) (cdOffset + cdSize);
            boolean sawManifest = false;
            for (int i = 0; i < totalEntries; i++) {
                if (end - pos < 46) return null;
                if (u32(raw, pos) != 0x02014b50L) return null;
                int method = u16(raw, pos + 10);
                long compSize = u32(raw, pos + 20);
                long uncompSize = u32(raw, pos + 24);
                int nameLen = u16(raw, pos + 28);
                int extraLen = u16(raw, pos + 30);
                int commentLen = u16(raw, pos + 32);
                long lfhOff = u32(raw, pos + 42);
                if (compSize == 0xFFFFFFFFL || uncompSize == 0xFFFFFFFFL || lfhOff == 0xFFFFFFFFL) {
                    return null;
                }
                if (compSize > Integer.MAX_VALUE || uncompSize > Integer.MAX_VALUE) return null;
                if (method != 0 && method != 8) return null;
                if (method == 0 && compSize != uncompSize) return null;
                long entryLen = 46L + nameLen + extraLen + commentLen;
                if (entryLen > (long) (end - pos)) return null;
                String name = new String(raw, pos + 46, nameLen, UTF_8);
                pos += (int) entryLen;
                if (name.endsWith("/")) continue;
                if (lfhOff + 30 > cdOffset) return null;
                int lo = (int) lfhOff;
                if (u32(raw, lo) != 0x04034b50L) return null;
                int lfhNameLen = u16(raw, lo + 26);
                int lfhExtraLen = u16(raw, lo + 28);
                long dataOff = lfhOff + 30L + lfhNameLen + lfhExtraLen;
                if (dataOff + compSize > cdOffset) return null;
                out.add(new EntryRef(name, (int) dataOff, (int) compSize, (int) uncompSize,
                        method == 8, null, sawManifest));
                if (trackManifest && name.equals(MANIFEST_NAME)) sawManifest = true;
            }
            if (pos != end) return null;
            return out;
        }

        private static RawZip loadViaZipFile(Path path, boolean trackManifest) throws IOException {
            List<EntryRef> out = new ArrayList<>();
            long total = 0;
            boolean sawManifest = false;
            try (ZipFile zf = new ZipFile(path.toFile())) {
                Enumeration<? extends ZipEntry> en = zf.entries();
                while (en.hasMoreElements()) {
                    ZipEntry ze = en.nextElement();
                    if (ze.isDirectory()) continue;
                    String name = ze.getName();
                    byte[] data;
                    try (InputStream is = zf.getInputStream(ze)) {
                        data = is.readAllBytes();
                    }
                    total += data.length;
                    out.add(new EntryRef(name, 0, data.length, data.length, false, data, sawManifest));
                    if (trackManifest && name.equals(MANIFEST_NAME)) sawManifest = true;
                }
            }
            return new RawZip(null, out, total);
        }
    }

    private static final class CachedJar {
        final byte[] raw;
        final long accountedBytes;
        final String originalJarPath; // from META-INF/MANIFEST.MF Original-Jar-Path, or null
        final Map<ClassSymbol, EntryRef> directClasses;
        final Map<ClassSymbol, EntryRef> transitiveClasses;
        final Map<ModuleSymbol, EntryRef> modules;
        final Map<String, EntryRef> resources;
        final Map<String, Map<String, ClassSymbol>> pkgBySimpleName;
        final Set<String> allPackages; // includes ancestor prefixes and "" if non-empty

        CachedJar(byte[] raw, long accountedBytes, String originalJarPath,
                  Map<ClassSymbol, EntryRef> directClasses,
                  Map<ClassSymbol, EntryRef> transitiveClasses,
                  Map<ModuleSymbol, EntryRef> modules,
                  Map<String, EntryRef> resources,
                  Map<String, Map<String, ClassSymbol>> pkgBySimpleName,
                  Set<String> allPackages) {
            this.raw = raw;
            this.accountedBytes = accountedBytes;
            this.originalJarPath = originalJarPath;
            this.directClasses = directClasses;
            this.transitiveClasses = transitiveClasses;
            this.modules = modules;
            this.resources = resources;
            this.pkgBySimpleName = pkgBySimpleName;
            this.allPackages = allPackages;
        }

        static CachedJar load(Path path) throws IOException {
            RawZip zip = RawZip.load(path, true);
            Map<ClassSymbol, EntryRef> direct = new LinkedHashMap<>();
            Map<ClassSymbol, EntryRef> transitive = new LinkedHashMap<>();
            Map<ModuleSymbol, EntryRef> modules = new LinkedHashMap<>();
            Map<String, EntryRef> resources = new LinkedHashMap<>();
            Map<String, Map<String, ClassSymbol>> pkgBySimple = new HashMap<>();
            Set<String> allPkgs = new HashSet<>();
            String origJarPath = null;
            String curJarForModule = path.toString();

            for (EntryRef e : zip.entries) {
                String name = e.name;
                if (name.equals(MANIFEST_NAME)) {
                    Manifest mf = new Manifest(new ByteArrayInputStream(e.read(zip.raw)));
                    String orig = (String) mf.getMainAttributes().get(ORIGINAL_JAR_PATH);
                    if (orig != null) {
                        origJarPath = orig;
                        curJarForModule = orig;
                    }
                    continue;
                }
                if (name.startsWith(TRANSITIVE_PREFIX)) {
                    if (!name.endsWith(TRANSITIVE_SUFFIX)) continue;
                    String bin = name.substring(TRANSITIVE_PREFIX.length(),
                            name.length() - TRANSITIVE_SUFFIX.length());
                    ClassSymbol sym = new ClassSymbol(bin);
                    if (transitive.putIfAbsent(sym, e) == null) {
                        indexSymbol(pkgBySimple, allPkgs, sym);
                    }
                    continue;
                }
                if (!name.endsWith(".class")) {
                    resources.put(name, e);
                    continue;
                }
                if (name.substring(name.lastIndexOf('/') + 1).equals("module-info.class")) {
                    ModuleInfo mi = BytecodeBinder.bindModuleInfo(curJarForModule, e.supplier(zip.raw));
                    modules.put(new ModuleSymbol(mi.name()), e);
                    continue;
                }
                ClassSymbol sym = new ClassSymbol(name.substring(0, name.length() - ".class".length()));
                if (direct.putIfAbsent(sym, e) == null) {
                    indexSymbol(pkgBySimple, allPkgs, sym);
                }
            }
            return new CachedJar(zip.raw, zip.accountedBytes, origJarPath,
                    direct, transitive, modules, resources, pkgBySimple, allPkgs);
        }

        private static void indexSymbol(Map<String, Map<String, ClassSymbol>> pkgBySimple,
                                        Set<String> allPkgs, ClassSymbol sym) {
            String bin = sym.binaryName();
            int slash = bin.lastIndexOf('/');
            String pkg = slash < 0 ? "" : bin.substring(0, slash);
            String leaf = slash < 0 ? bin : bin.substring(slash + 1);
            pkgBySimple.computeIfAbsent(pkg, k -> new LinkedHashMap<>()).putIfAbsent(leaf, sym);
            addPackagePrefixes(allPkgs, pkg);
        }

        private static void addPackagePrefixes(Set<String> allPkgs, String pkg) {
            String cur = pkg;
            while (allPkgs.add(cur) && !cur.isEmpty()) {
                int slash = cur.lastIndexOf('/');
                cur = slash < 0 ? "" : cur.substring(0, slash);
            }
        }
    }

    private static final class JarCache {
        final LinkedHashMap<Stamp, CachedJar> jars = new LinkedHashMap<>(16, 0.75f, true);
        final long limit;
        long bytes;
        long hits;
        long misses;
        long evictions;

        JarCache(long limit) { this.limit = limit; }

        CachedJar get(Path path, BasicFileAttributes stat) throws IOException {
            Stamp stamp = Stamp.of(path, stat);
            CachedJar cached = jars.get(stamp);
            if (cached != null) {
                hits++;
                return cached;
            }
            misses++;
            CachedJar loaded = CachedJar.load(path);
            if (loaded.accountedBytes <= limit) {
                Iterator<Map.Entry<Stamp, CachedJar>> it = jars.entrySet().iterator();
                while (it.hasNext() && loaded.accountedBytes > limit - bytes) {
                    Map.Entry<Stamp, CachedJar> victim = it.next();
                    bytes -= victim.getValue().accountedBytes;
                    it.remove();
                    evictions++;
                }
                jars.put(stamp, loaded);
                bytes += loaded.accountedBytes;
            }
            return loaded;
        }
    }

    // Turbine AST nodes (com.google.turbine.tree.* and .model.*) and SourceFile are immutable
    // (only SourceFile.lineMap is lazily memoized from final source text). Keying on both the
    // exact CLI sourcePath (for diagnostics / manifest proto) and normalized resolvedPath (across
    // cwds) plus (fileKey, mtime_ns, size) and charset prevents aliasing across edits or symlinks.
    private static final class AstKey {
        final String sourcePath;
        final Path resolvedPath;
        final Stamp stamp;
        final String charset;
        final boolean isSourceJar;
        final int hash;

        AstKey(String sourcePath, Path resolvedPath, Stamp stamp, String charset, boolean isSourceJar) {
            this.sourcePath = sourcePath;
            this.resolvedPath = resolvedPath;
            this.stamp = stamp;
            this.charset = charset;
            this.isSourceJar = isSourceJar;
            int h = sourcePath.hashCode();
            h = 31 * h + resolvedPath.hashCode();
            h = 31 * h + stamp.hash;
            h = 31 * h + charset.hashCode();
            h = 31 * h + (isSourceJar ? 1 : 0);
            this.hash = h;
        }

        @Override public int hashCode() { return hash; }
        @Override public boolean equals(Object o) {
            if (this == o) return true;
            if (!(o instanceof AstKey other)) return false;
            return isSourceJar == other.isSourceJar
                    && stamp.equals(other.stamp)
                    && sourcePath.equals(other.sourcePath)
                    && resolvedPath.equals(other.resolvedPath)
                    && charset.equals(other.charset);
        }
    }

    private static final class AstEntry {
        final Tree.CompUnit unit;
        final ImmutableList<Tree.CompUnit> units;
        final long estimatedBytes;

        AstEntry(Tree.CompUnit unit, ImmutableList<Tree.CompUnit> units, long estimatedBytes) {
            this.unit = unit;
            this.units = units;
            this.estimatedBytes = estimatedBytes;
        }
    }

    private static final class AstCache {
        private static final String UTF8_NAME = UTF_8.name();
        final LinkedHashMap<AstKey, AstEntry> entries = new LinkedHashMap<>(64, 0.75f, true);
        final HashMap<Path, List<AstKey>> keysByPath = new HashMap<>();
        final long limit;
        long bytes;
        long hits;
        long misses;
        long evictions;

        AstCache(long limit) { this.limit = limit; }

        private static long estimateBytes(long utf8Bytes) {
            if (utf8Bytes >= (Long.MAX_VALUE - 512L) / 2L) return Long.MAX_VALUE;
            return Math.max(utf8Bytes * 2L + 512L, 1024L);
        }

        private void removeFromPathIndex(AstKey key) {
            List<AstKey> list = keysByPath.get(key.resolvedPath);
            if (list == null) return;
            list.remove(key);
            if (list.isEmpty()) keysByPath.remove(key.resolvedPath);
        }

        private void evictByPath(Path norm) {
            List<AstKey> list = keysByPath.remove(norm);
            if (list == null) return;
            for (AstKey k : list) {
                AstEntry removed = entries.remove(k);
                if (removed != null) {
                    bytes -= removed.estimatedBytes;
                    evictions++;
                }
            }
        }

        private void evictStaleForPath(Path norm, Stamp stamp) {
            List<AstKey> list = keysByPath.get(norm);
            if (list == null) return;
            Iterator<AstKey> it = list.iterator();
            while (it.hasNext()) {
                AstKey k = it.next();
                if (!k.stamp.equals(stamp)) {
                    it.remove();
                    AstEntry removed = entries.remove(k);
                    if (removed != null) {
                        bytes -= removed.estimatedBytes;
                        evictions++;
                    }
                }
            }
            if (list.isEmpty()) keysByPath.remove(norm);
        }

        private void put(AstKey key, AstEntry entry) {
            if (entry.estimatedBytes > limit) return;
            Iterator<Map.Entry<AstKey, AstEntry>> it = entries.entrySet().iterator();
            while (it.hasNext() && entry.estimatedBytes > limit - bytes) {
                Map.Entry<AstKey, AstEntry> victim = it.next();
                bytes -= victim.getValue().estimatedBytes;
                removeFromPathIndex(victim.getKey());
                it.remove();
                evictions++;
            }
            AstEntry prev = entries.put(key, entry);
            if (prev != null) {
                bytes -= prev.estimatedBytes;
            } else {
                keysByPath.computeIfAbsent(key.resolvedPath, k -> new ArrayList<>(1)).add(key);
            }
            bytes += entry.estimatedBytes;
        }

        Tree.CompUnit getSource(Path resolved, String sourcePath) throws IOException {
            Path norm = resolved.normalize();
            BasicFileAttributes stat;
            try {
                stat = Files.readAttributes(resolved, BasicFileAttributes.class);
            } catch (IOException e) {
                evictByPath(norm);
                throw e;
            }
            if (!stat.isRegularFile()) {
                evictByPath(norm);
                String content = new String(Files.readAllBytes(resolved), UTF_8);
                return Parser.parse(new SourceFile(sourcePath, content));
            }
            Stamp stamp = Stamp.of(resolved, stat);
            AstKey key = new AstKey(sourcePath, norm, stamp, UTF8_NAME, false);
            AstEntry hit = entries.get(key);
            if (hit != null) {
                hits++;
                return hit.unit;
            }
            misses++;
            evictStaleForPath(norm, stamp);
            byte[] raw = Files.readAllBytes(resolved);
            Tree.CompUnit unit = Parser.parse(new SourceFile(sourcePath, new String(raw, UTF_8)));
            if ((long) raw.length == stat.size()) {
                put(key, new AstEntry(unit, null, estimateBytes(raw.length)));
            }
            return unit;
        }

        ImmutableList<Tree.CompUnit> getSourceJar(Path resolved) throws IOException {
            Path norm = resolved.normalize();
            BasicFileAttributes stat;
            try {
                stat = Files.readAttributes(resolved, BasicFileAttributes.class);
            } catch (IOException e) {
                evictByPath(norm);
                throw e;
            }
            if (!stat.isRegularFile()) {
                evictByPath(norm);
                return parseSourceJarUncached(resolved);
            }
            Stamp stamp = Stamp.of(resolved, stat);
            AstKey key = new AstKey("", norm, stamp, UTF8_NAME, true);
            AstEntry hit = entries.get(key);
            if (hit != null) {
                hits++;
                return hit.units;
            }
            misses++;
            evictStaleForPath(norm, stamp);
            RawZip zip = RawZip.load(resolved, false);
            ImmutableList.Builder<Tree.CompUnit> out = ImmutableList.builder();
            long totalUtf8 = 0;
            int count = 0;
            for (EntryRef e : zip.entries) {
                if (e.name.endsWith(".java")) {
                    byte[] data = e.read(zip.raw);
                    out.add(Parser.parse(new SourceFile(e.name, new String(data, UTF_8))));
                    totalUtf8 = totalUtf8 > Long.MAX_VALUE - data.length
                            ? Long.MAX_VALUE : totalUtf8 + data.length;
                    count++;
                }
            }
            ImmutableList<Tree.CompUnit> list = out.build();
            boolean sizeStable = zip.raw != null
                    ? (long) zip.raw.length == stat.size()
                    : Files.size(resolved) == stat.size();
            if (sizeStable) {
                long est = estimateBytes(totalUtf8);
                long overhead = (long) count * 512L;
                est = est > Long.MAX_VALUE - overhead ? Long.MAX_VALUE : est + overhead;
                put(key, new AstEntry(null, list, est));
            }
            return list;
        }

        private static ImmutableList<Tree.CompUnit> parseSourceJarUncached(Path resolved)
                throws IOException {
            RawZip zip = RawZip.load(resolved, false);
            ImmutableList.Builder<Tree.CompUnit> out = ImmutableList.builder();
            for (EntryRef e : zip.entries) {
                if (e.name.endsWith(".java")) {
                    out.add(Parser.parse(new SourceFile(e.name, new String(e.read(zip.raw), UTF_8))));
                }
            }
            return out.build();
        }
    }

    private static final class CtSymCache {
        final LinkedHashMap<Stamp, RawZip> rawZips = new LinkedHashMap<>(4, 0.75f, true);
        final LinkedHashMap<CtSymKey, Optional<ClassPath>> releases = new LinkedHashMap<>(8, 0.75f, true);
        long hits;
        long misses;

        ClassPath bind(Path ctSymPath, int release, boolean cacheEnabled) throws IOException {
            if (!cacheEnabled) {
                RawZip raw = RawZip.load(ctSymPath, false);
                return buildRelease(ctSymPath, raw, release);
            }
            BasicFileAttributes stat = Files.readAttributes(ctSymPath, BasicFileAttributes.class);
            Stamp stamp = Stamp.of(ctSymPath, stat);
            CtSymKey key = new CtSymKey(stamp, release);
            Optional<ClassPath> cached = releases.get(key);
            if (cached != null) {
                hits++;
                return cached.orElse(null);
            }
            misses++;
            RawZip raw = rawZips.get(stamp);
            if (raw == null) {
                if (rawZips.size() >= 2) {
                    Iterator<Stamp> it = rawZips.keySet().iterator();
                    if (it.hasNext()) { it.next(); it.remove(); }
                }
                raw = RawZip.load(ctSymPath, false);
                rawZips.put(stamp, raw);
            }
            ClassPath cp = buildRelease(ctSymPath, raw, release);
            if (releases.size() >= MAX_CTSYM_RELEASES) {
                Iterator<CtSymKey> it = releases.keySet().iterator();
                if (it.hasNext()) { it.next(); it.remove(); }
            }
            releases.put(key, Optional.ofNullable(cp));
            return cp;
        }

        private static char formatReleaseVersion(int n) {
            if (n <= 4 || n >= 36) {
                throw new IllegalArgumentException("invalid release version: " + n);
            }
            return n < 10 ? (char) ('0' + n) : (char) ('A' + n - 10);
        }

        private static ClassPath buildRelease(Path ctSymPath, RawZip zip, int release) {
            char relChar = formatReleaseVersion(release);
            String pathStr = ctSymPath.toString();
            Map<ClassSymbol, BytecodeBoundClass> map = new HashMap<>();
            Map<ModuleSymbol, ModuleInfo> modules = new HashMap<>();
            Env<ClassSymbol, BytecodeBoundClass> selfEnv = map::get;
            for (EntryRef e : zip.entries) {
                String name = e.name;
                if (!name.endsWith(".sig")) continue;
                int firstSlash = name.indexOf('/');
                if (firstSlash < 0) continue;
                if (name.indexOf(relChar) < 0 || name.substring(0, firstSlash).indexOf(relChar) < 0) {
                    continue;
                }
                int secondSlash = name.indexOf('/', firstSlash + 1);
                if (secondSlash < 0) continue;
                if (name.substring(name.lastIndexOf('/') + 1).equals("module-info.sig")) {
                    ModuleInfo mi = BytecodeBinder.bindModuleInfo(name, e.supplier(zip.raw));
                    modules.put(new ModuleSymbol(mi.name()), mi);
                } else {
                    ClassSymbol sym = new ClassSymbol(name.substring(secondSlash + 1, name.length() - 4));
                    if (!map.containsKey(sym)) {
                        map.put(sym, new BytecodeBoundClass(sym, e.supplier(zip.raw), selfEnv,
                                pathStr + "!" + name));
                    }
                }
            }
            if (map.isEmpty()) return null;
            SimpleEnv<ClassSymbol, BytecodeBoundClass> env = new SimpleEnv<>(ImmutableMap.copyOf(map));
            SimpleEnv<ModuleSymbol, ModuleInfo> modEnv = new SimpleEnv<>(ImmutableMap.copyOf(modules));
            TopLevelIndex index = SimpleTopLevelIndex.of(env.asMap().keySet());
            return new ClassPath() {
                @Override public Env<ClassSymbol, BytecodeBoundClass> env() { return env; }
                @Override public Env<ModuleSymbol, ModuleInfo> moduleEnv() { return modEnv; }
                @Override public TopLevelIndex index() { return index; }
                @Override public Supplier<byte[]> resource(String input) { return null; }
            };
        }
    }

    // ---- Per-job ClassPath view over cached JARs (zero cross-job retention) ----

    private static final class JarSlot {
        final CachedJar jar;
        final String cliPath;

        JarSlot(CachedJar jar, String cliPath) {
            this.jar = jar;
            this.cliPath = cliPath;
        }

        String jarPathFor(EntryRef e) {
            return (e.afterManifestOverride && jar.originalJarPath != null)
                    ? jar.originalJarPath : cliPath;
        }
    }

    private static final class JobClassPath implements ClassPath {
        private static final BytecodeBoundClass MISSING =
                new BytecodeBoundClass(ClassSymbol.OBJECT, () -> new byte[0], s -> null, "");

        private final List<JarSlot> slots;
        private final Map<String, List<JarSlot>> pkgToSlots = new HashMap<>();
        private final Set<String> allPackages = new HashSet<>();
        private final HashMap<ClassSymbol, BytecodeBoundClass> resolved = new HashMap<>();
        private final Env<ClassSymbol, BytecodeBoundClass> env;
        private final Env<ModuleSymbol, ModuleInfo> modEnv;
        private final TopLevelIndex index;

        JobClassPath(List<JarSlot> slots) {
            this.slots = slots;
            Map<ModuleSymbol, ModuleInfo> mods = null;
            for (JarSlot slot : slots) {
                for (String pkg : slot.jar.pkgBySimpleName.keySet()) {
                    pkgToSlots.computeIfAbsent(pkg, k -> new ArrayList<>(2)).add(slot);
                }
                allPackages.addAll(slot.jar.allPackages);
                if (!slot.jar.modules.isEmpty()) {
                    if (mods == null) mods = new HashMap<>();
                    for (Map.Entry<ModuleSymbol, EntryRef> me : slot.jar.modules.entrySet()) {
                        EntryRef e = me.getValue();
                        mods.put(me.getKey(), BytecodeBinder.bindModuleInfo(
                                slot.jarPathFor(e), e.supplier(slot.jar.raw)));
                    }
                }
            }
            this.modEnv = mods == null
                    ? new SimpleEnv<>(ImmutableMap.of())
                    : new SimpleEnv<>(ImmutableMap.copyOf(mods));
            this.env = this::lookupClass;
            this.index = new JobTopLevelIndex();
        }

        private BytecodeBoundClass lookupClass(ClassSymbol sym) {
            BytecodeBoundClass hit = resolved.get(sym);
            if (hit != null) return hit == MISSING ? null : hit;
            List<JarSlot> candidates = pkgToSlots.get(sym.packageName());
            if (candidates != null) {
                for (int i = 0; i < candidates.size(); i++) {
                    JarSlot slot = candidates.get(i);
                    EntryRef e = slot.jar.directClasses.get(sym);
                    if (e != null) {
                        BytecodeBoundClass b = new BytecodeBoundClass(
                                sym, e.supplier(slot.jar.raw), env, slot.jarPathFor(e));
                        resolved.put(sym, b);
                        return b;
                    }
                }
                for (int i = 0; i < candidates.size(); i++) {
                    JarSlot slot = candidates.get(i);
                    EntryRef e = slot.jar.transitiveClasses.get(sym);
                    if (e != null) {
                        BytecodeBoundClass b = new BytecodeBoundClass(
                                sym, e.supplier(slot.jar.raw), env, slot.jarPathFor(e));
                        resolved.put(sym, b);
                        return b;
                    }
                }
            }
            resolved.put(sym, MISSING);
            return null;
        }

        @Override public Env<ClassSymbol, BytecodeBoundClass> env() { return env; }
        @Override public Env<ModuleSymbol, ModuleInfo> moduleEnv() { return modEnv; }
        @Override public TopLevelIndex index() { return index; }

        @Override public Supplier<byte[]> resource(String input) {
            // ClassPathBinder uses Map.put for resources, so the last JAR wins.
            for (int i = slots.size() - 1; i >= 0; i--) {
                JarSlot slot = slots.get(i);
                EntryRef e = slot.jar.resources.get(input);
                if (e != null) return e.supplier(slot.jar.raw);
            }
            return null;
        }

        private final class JobTopLevelIndex implements TopLevelIndex {
            private final Scope rootScope = key -> {
                StringBuilder pkgBuf = new StringBuilder();
                LookupKey cur = key;
                int remaining = key.simpleNames().size();
                for (int i = 0; i < remaining; i++) {
                    String seg = cur.first().value();
                    String pkg = i == 0 ? "" : pkgBuf.toString();
                    List<JarSlot> candidates = pkgToSlots.get(pkg);
                    if (candidates != null) {
                        for (int j = 0; j < candidates.size(); j++) {
                            ClassSymbol sym = candidates.get(j).jar.pkgBySimpleName.get(pkg).get(seg);
                            if (sym != null) return new LookupResult(sym, cur);
                        }
                    }
                    if (i > 0) pkgBuf.append('/');
                    pkgBuf.append(seg);
                    if (!allPackages.contains(pkgBuf.toString())) return null;
                    if (i + 1 < remaining) cur = cur.rest();
                }
                return null;
            };

            @Override public Scope scope() { return rootScope; }

            @Override public PackageScope lookupPackage(Iterable<String> names) {
                StringBuilder sb = new StringBuilder();
                boolean first = true;
                for (String name : names) {
                    if (name.isEmpty()) throw new IllegalArgumentException("Empty package name");
                    if (!first) sb.append('/');
                    first = false;
                    sb.append(name);
                }
                String pkg = sb.toString();
                if (!pkg.isEmpty() && !allPackages.contains(pkg)) return null;
                List<JarSlot> candidates = pkgToSlots.get(pkg);
                if (candidates == null || candidates.isEmpty()) {
                    return new PackageScope() {
                        @Override public LookupResult lookup(LookupKey key) { return null; }
                        @Override public Iterable<ClassSymbol> classes() { return Collections.emptyList(); }
                    };
                }
                return new PackageScope() {
                    @Override public LookupResult lookup(LookupKey key) {
                        String seg = key.first().value();
                        for (int i = 0; i < candidates.size(); i++) {
                            ClassSymbol sym = candidates.get(i).jar.pkgBySimpleName.get(pkg).get(seg);
                            if (sym != null) return new LookupResult(sym, key);
                        }
                        return null;
                    }

                    @Override public Iterable<ClassSymbol> classes() {
                        if (candidates.size() == 1) {
                            return Collections.unmodifiableCollection(
                                    candidates.get(0).jar.pkgBySimpleName.get(pkg).values());
                        }
                        LinkedHashSet<ClassSymbol> all = new LinkedHashSet<>();
                        for (int i = 0; i < candidates.size(); i++) {
                            all.addAll(candidates.get(i).jar.pkgBySimpleName.get(pkg).values());
                        }
                        return all;
                    }
                };
            }
        }
    }

    // ---- Turbine compilation ----

    private ClassPath bindClasspath(Path cwd, Collection<String> entries) throws IOException {
        List<JarSlot> slots = new ArrayList<>(entries.size());
        for (String entry : entries) {
            Path resolved = cwd.resolve(entry);
            BasicFileAttributes stat = Files.readAttributes(resolved, BasicFileAttributes.class);
            if (!stat.isRegularFile()) return null;
            CachedJar jar = cacheEnabled ? jarCache.get(resolved, stat) : CachedJar.load(resolved);
            slots.add(new JarSlot(jar, entry));
        }
        return new JobClassPath(slots);
    }

    private ClassPath resolveBootclasspath(Path cwd, TurbineOptions opts, String javaHome)
            throws IOException {
        OptionalInt release = opts.languageVersion().release();
        Optional<String> system = opts.system();
        if (release.isPresent() && system.isPresent()) {
            return null; // Let Main.compile report UsageException identically.
        }
        if (release.isPresent()) {
            int rel = release.getAsInt();
            Path ctSym = locateCtSym(javaHome);
            ClassPath cp = ctSymCache.bind(ctSym, rel, cacheEnabled);
            if (cp != null) return cp;
            int spec = Integer.parseInt(System.getProperty("java.specification.version", "0"));
            if (rel == spec) return JimageClassBinder.bindDefault();
            return null; // Let Main.compile report UsageException("not a supported release: ...").
        }
        if (system.isPresent()) return null;
        return bindClasspath(cwd, opts.bootClassPath());
    }

    private static Path locateCtSym(String javaHome) {
        String override = System.getProperty("turbine.ctSymPath");
        if (override != null) {
            Path p = Path.of(override);
            if (!Files.exists(p)) throw new IllegalStateException("ct.sym does not exist at " + p);
            return p;
        }
        Objects.requireNonNull(javaHome, "attempted to use --release, but JAVA_HOME is not set");
        Path p = Path.of(javaHome).resolve("lib/ct.sym");
        if (!Files.exists(p)) throw new IllegalStateException("lib/ct.sym does not exist in " + javaHome);
        return p;
    }

    private ImmutableList<Tree.CompUnit> parseAll(Path cwd, TurbineOptions opts)
            throws IOException {
        ImmutableList.Builder<Tree.CompUnit> units = ImmutableList.builder();
        for (String source : opts.sources()) {
            Path path = cwd.resolve(source);
            if (astCacheEnabled) {
                units.add(astCache.getSource(path, source));
            } else {
                String content = new String(Files.readAllBytes(path), UTF_8);
                units.add(Parser.parse(new SourceFile(source, content)));
            }
        }
        for (String sourceJar : opts.sourceJars()) {
            Path path = cwd.resolve(sourceJar);
            if (astCacheEnabled) {
                units.addAll(astCache.getSourceJar(path));
            } else {
                units.addAll(AstCache.parseSourceJarUncached(path));
            }
        }
        return units.build();
    }

    private boolean compileCached(Path cwd, TurbineOptions opts, String javaHome) throws IOException {
        if (opts.help()) return false;
        if (opts.output().isEmpty() && opts.gensrcOutput().isEmpty() && opts.resourceOutput().isEmpty()) {
            return false;
        }
        if (opts.system().isPresent() || opts.profile().isPresent()) {
            return false;
        }
        // Check reduced classpath mode inputs exist before committing to cached path.
        TurbineOptions.ReducedClasspathMode mode = opts.reducedClasspathMode();
        if (mode == TurbineOptions.ReducedClasspathMode.JAVABUILDER_REDUCED
                && opts.directJars().isEmpty()) {
            mode = TurbineOptions.ReducedClasspathMode.NONE;
        }
        if (mode != TurbineOptions.ReducedClasspathMode.NONE
                && mode != TurbineOptions.ReducedClasspathMode.BAZEL_FALLBACK) {
            return false;
        }

        ClassPath bootclasspath;
        try {
            bootclasspath = resolveBootclasspath(cwd, opts, javaHome);
        } catch (IllegalArgumentException | IllegalStateException
                | IOException | java.io.UncheckedIOException e) {
            return false;
        }
        if (bootclasspath == null) return false;

        // Pre-verify classpath entries are regular files and build ClassPath before parsing.
        ClassPath classpath;
        try {
            classpath = bindClasspath(cwd, opts.classPath());
        } catch (IOException | java.io.UncheckedIOException e) {
            return false; // Missing/unreadable jar: fall back to Main.compile diagnostics.
        }
        if (classpath == null) return false;

        ImmutableList<Tree.CompUnit> units = parseAll(cwd, opts);
        // Reuse JobClassPath even with processors: resolving the entire CLI for
        // Main.compile would write absolute paths into TurbineTransitiveJar and
        // jdeps. Only the processor loader needs resolved paths, not the binder.
        ClassLoader loader = Processing.processorLoader(
                resolveList(cwd, opts.processorPath()), opts.builtinProcessors());
        // An empty processor path borrows Turbine's own application loader.
        URLClassLoader owned = !opts.processorPath().isEmpty() && loader instanceof URLClassLoader urls
                ? urls : null;
        Binder.BindingResult bound;
        try (owned) {
            var processors = Processing.initializeProcessors(opts.languageVersion().sourceVersion(),
                    opts.javacOpts(), opts.processors(), loader);
            bound = Binder.bind(units, classpath, processors, bootclasspath, Optional.empty());
        }

        if (opts.outputDeps().isPresent() || opts.headerCompilationOutput().isPresent()
                || opts.output().isPresent() || opts.outputManifest().isPresent()) {
            Lower.LowerOptions lowerOpts = Lower.LowerOptions.builder()
                    .languageVersion(opts.languageVersion())
                    .emitPrivateFields(opts.javacOpts().contains("-XDturbine.emitPrivateFields"))
                    .methodParameters(!opts.javacOpts().contains("-XDturbine.noMethodParameters"))
                    .build();
            Lower.Lowered lowered = Lower.lowerAll(
                    lowerOpts, bound.units(), bound.modules(), bound.classPathEnv());
            if (opts.outputDeps().isPresent()) {
                DepsProto.Dependencies deps = Dependencies.collectDeps(
                        opts.targetLabel(), bootclasspath, bound, lowered);
                Path out = cwd.resolve(opts.outputDeps().get());
                Path parent = out.getParent();
                if (parent != null) Files.createDirectories(parent);
                try (OutputStream os = new BufferedOutputStream(Files.newOutputStream(out))) {
                    deps.writeTo(os);
                }
            }
            if (opts.output().isPresent()) {
                Map<String, byte[]> transitive = opts.headerCompilationOutput().isPresent()
                        ? ImmutableMap.of()
                        : Transitive.collectDeps(bootclasspath, bound);
                writeOutput(cwd.resolve(opts.output().get()), opts,
                        bound.generatedClasses(), lowered.bytes(), transitive);
            }
            if (opts.headerCompilationOutput().isPresent()) {
                writeHeaderCompilationOutput(
                        cwd.resolve(opts.headerCompilationOutput().get()),
                        opts,
                        Transitive.trimOutput(lowered.bytes()),
                        Transitive.collectDeps(bootclasspath, bound));
            }
            if (opts.outputManifest().isPresent()) {
                writeManifestProto(cwd.resolve(opts.outputManifest().get()),
                        bound.units(), bound.generatedSources());
            }
        }
        if (opts.gensrcOutput().isPresent()) {
            writeSources(cwd.resolve(opts.gensrcOutput().get()), bound.generatedSources());
        }
        if (opts.resourceOutput().isPresent()) {
            writeResources(cwd.resolve(opts.resourceOutput().get()), bound.generatedClasses());
        }
        return true;
    }

    private static void writeOutput(Path out, TurbineOptions opts,
                                    Map<String, byte[]> generatedClasses,
                                    Map<String, byte[]> loweredBytes,
                                    Map<String, byte[]> transitive) throws IOException {
        try (OutputStream os = Files.newOutputStream(out);
             BufferedOutputStream bos = new BufferedOutputStream(os, IO_BUFFER_SIZE);
             JarOutputStream jos = new JarOutputStream(bos)) {
            if (opts.targetLabel().isPresent()) {
                writeManifest(jos, manifest(opts));
            }
            for (Map.Entry<String, byte[]> e : transitive.entrySet()) {
                addEntry(jos, TRANSITIVE_PREFIX + e.getKey() + TRANSITIVE_SUFFIX, e.getValue());
            }
            for (Map.Entry<String, byte[]> e : loweredBytes.entrySet()) {
                addEntry(jos, e.getKey() + ".class", e.getValue());
            }
            for (Map.Entry<String, byte[]> e : generatedClasses.entrySet()) {
                addEntry(jos, e.getKey(), e.getValue());
            }
        }
    }

    private static void writeHeaderCompilationOutput(Path out, TurbineOptions opts,
                                                     Map<String, byte[]> trimmed,
                                                     Map<String, byte[]> transitive)
            throws IOException {
        try (OutputStream os = Files.newOutputStream(out);
             BufferedOutputStream bos = new BufferedOutputStream(os, IO_BUFFER_SIZE);
             JarOutputStream jos = new JarOutputStream(bos)) {
            Manifest mf = manifest();
            if (opts.output().isPresent()) {
                mf.getMainAttributes().put(ORIGINAL_JAR_PATH, opts.output().get());
            }
            writeManifest(jos, mf);
            for (Map.Entry<String, byte[]> e : transitive.entrySet()) {
                addEntry(jos, TRANSITIVE_PREFIX + e.getKey() + TRANSITIVE_SUFFIX, e.getValue());
            }
            for (Map.Entry<String, byte[]> e : trimmed.entrySet()) {
                addEntry(jos, e.getKey() + ".class", e.getValue());
            }
        }
    }

    private static void writeManifestProto(Path out,
                                           ImmutableMap<ClassSymbol, SourceTypeBoundClass> units,
                                           ImmutableMap<String, SourceFile> generatedSources)
            throws IOException {
        ManifestProto.Manifest.Builder mf = ManifestProto.Manifest.newBuilder();
        for (Map.Entry<ClassSymbol, SourceTypeBoundClass> e : units.entrySet()) {
            String srcPath = e.getValue().source().path();
            mf.addCompilationUnit(ManifestProto.CompilationUnit.newBuilder()
                    .setPath(srcPath)
                    .setPkg(e.getKey().packageName())
                    .addTopLevel(e.getKey().simpleName())
                    .setGeneratedByAnnotationProcessor(generatedSources.containsKey(srcPath))
                    .build());
        }
        try (OutputStream os = new BufferedOutputStream(Files.newOutputStream(out))) {
            mf.build().writeTo(os);
        }
    }

    private static void writeSources(Path out, ImmutableMap<String, SourceFile> generated)
            throws IOException {
        if (Files.isDirectory(out)) {
            for (SourceFile sf : generated.values()) {
                Path target = out.resolve(sf.path());
                Path parent = target.getParent();
                if (parent != null) Files.createDirectories(parent);
                Files.write(target, sf.source().getBytes(UTF_8));
            }
            return;
        }
        try (OutputStream os = Files.newOutputStream(out);
             BufferedOutputStream bos = new BufferedOutputStream(os, IO_BUFFER_SIZE);
             JarOutputStream jos = new JarOutputStream(bos)) {
            writeManifest(jos, manifest());
            for (SourceFile sf : generated.values()) {
                addEntry(jos, sf.path(), sf.source().getBytes(UTF_8));
            }
        }
    }

    private static void writeResources(Path out, ImmutableMap<String, byte[]> resources)
            throws IOException {
        if (Files.isDirectory(out)) {
            for (Map.Entry<String, byte[]> e : resources.entrySet()) {
                Path target = out.resolve(e.getKey());
                Path parent = target.getParent();
                if (parent != null) Files.createDirectories(parent);
                Files.write(target, e.getValue());
            }
            return;
        }
        try (OutputStream os = Files.newOutputStream(out);
             BufferedOutputStream bos = new BufferedOutputStream(os, IO_BUFFER_SIZE);
             JarOutputStream jos = new JarOutputStream(bos)) {
            for (Map.Entry<String, byte[]> e : resources.entrySet()) {
                addEntry(jos, e.getKey(), e.getValue());
            }
        }
    }

    private static void addEntry(JarOutputStream jos, String name, byte[] bytes) throws IOException {
        JarEntry je = new JarEntry(name);
        je.setTimeLocal(DEFAULT_TIMESTAMP);
        je.setMethod(ZipEntry.STORED);
        je.setSize(bytes.length);
        CRC32 crc = new CRC32();
        crc.update(bytes);
        je.setCrc(crc.getValue());
        jos.putNextEntry(je);
        jos.write(bytes);
    }

    private static void writeManifest(JarOutputStream jos, Manifest mf) throws IOException {
        addEntry(jos, MANIFEST_DIR, new byte[0]);
        ByteArrayOutputStream baos = new ByteArrayOutputStream();
        mf.write(baos);
        addEntry(jos, MANIFEST_NAME, baos.toByteArray());
    }

    private static Manifest manifest() {
        Manifest mf = new Manifest();
        Attributes attrs = mf.getMainAttributes();
        attrs.put(Attributes.Name.MANIFEST_VERSION, "1.0");
        if (attrs.getValue(CREATED_BY) == null) {
            attrs.put(CREATED_BY, "bazel");
        }
        return mf;
    }

    private static Manifest manifest(TurbineOptions opts) {
        Manifest mf = manifest();
        Attributes attrs = mf.getMainAttributes();
        if (opts.targetLabel().isPresent()) {
            attrs.put(TARGET_LABEL, opts.targetLabel().get());
        }
        if (opts.injectingRuleKind().isPresent()) {
            attrs.put(INJECTING_RULE_KIND, opts.injectingRuleKind().get());
        }
        return mf;
    }

    private static ImmutableList<String> resolveList(Path cwd, Collection<String> items) {
        ImmutableList.Builder<String> b = ImmutableList.builder();
        for (String item : items) b.add(cwd.resolve(item).toString());
        return b.build();
    }

    private static TurbineOptions resolveOptions(Path cwd, TurbineOptions opts) {
        TurbineOptions.Builder b = TurbineOptions.builder()
                .setSources(resolveList(cwd, opts.sources()))
                .setClassPath(resolveList(cwd, opts.classPath()))
                .setBootClassPath(resolveList(cwd, opts.bootClassPath()))
                .setLanguageVersion(opts.languageVersion())
                .setProcessorPath(resolveList(cwd, opts.processorPath()))
                .setProcessors(ImmutableList.copyOf(opts.processors()))
                .setBuiltinProcessors(ImmutableList.copyOf(opts.builtinProcessors()))
                .setSourceJars(resolveList(cwd, opts.sourceJars()))
                .setDirectJars(resolveList(cwd, opts.directJars()))
                .setDepsArtifacts(resolveList(cwd, opts.depsArtifacts()))
                .setHelp(opts.help())
                .addAllJavacOpts(opts.javacOpts())
                .setReducedClasspathMode(opts.reducedClasspathMode())
                .setFullClasspathLength(opts.fullClasspathLength())
                .setReducedClasspathLength(opts.reducedClasspathLength());
        if (opts.system().isPresent()) b.setSystem(cwd.resolve(opts.system().get()).toString());
        if (opts.output().isPresent()) b.setOutput(cwd.resolve(opts.output().get()).toString());
        if (opts.headerCompilationOutput().isPresent()) {
            b.setHeaderCompilationOutput(cwd.resolve(opts.headerCompilationOutput().get()).toString());
        }
        if (opts.outputDeps().isPresent()) b.setOutputDeps(cwd.resolve(opts.outputDeps().get()).toString());
        if (opts.outputManifest().isPresent()) {
            b.setOutputManifest(cwd.resolve(opts.outputManifest().get()).toString());
        }
        if (opts.targetLabel().isPresent()) b.setTargetLabel(opts.targetLabel().get());
        if (opts.injectingRuleKind().isPresent()) b.setInjectingRuleKind(opts.injectingRuleKind().get());
        if (opts.profile().isPresent()) b.setProfile(cwd.resolve(opts.profile().get()).toString());
        if (opts.gensrcOutput().isPresent()) b.setGensrcOutput(cwd.resolve(opts.gensrcOutput().get()).toString());
        if (opts.resourceOutput().isPresent()) {
            b.setResourceOutput(cwd.resolve(opts.resourceOutput().get()).toString());
        }
        return b.build();
    }

    // Matches TurbineOptionsParser.expandParamsFiles while resolving @files relative to cwd.
    private static void expandParams(Path cwd, Iterable<String> args, int depth,
                                     Set<Path> active, List<String> out) throws IOException {
        for (String arg : args) {
            if (arg.isEmpty()) continue;
            if (arg.charAt(0) == '\'') {
                if (arg.length() < 2 || arg.charAt(arg.length() - 1) != '\'') {
                    throw new IllegalArgumentException(arg);
                }
                arg = arg.substring(1, arg.length() - 1);
                if (arg.contains("\\'")) throw new IllegalArgumentException(arg);
            }
            if (arg.startsWith("@@")) {
                out.add(arg.substring(1));
            } else if (arg.startsWith("@")) {
                if (depth >= MAX_PARAM_DEPTH) {
                    throw new IOException("params file depth exceeded: " + arg);
                }
                Path file = cwd.resolve(arg.substring(1));
                if (!Files.exists(file)) {
                    throw new AssertionError(file + " does not exist");
                }
                Path canon = file.toRealPath();
                if (!active.add(canon)) {
                    throw new IOException("params file cycle: " + file);
                }
                try {
                    expandParams(cwd, Files.readAllLines(file), depth + 1, active, out);
                } finally {
                    active.remove(canon);
                }
            } else {
                out.add(arg);
            }
        }
    }

    private static List<String> escapeForParser(List<String> expanded) {
        List<String> out = new ArrayList<>(expanded.size());
        for (String s : expanded) {
            if (s.startsWith("@")) s = "@" + s;
            if (s.startsWith("'")) s = "'" + s + "'";
            out.add(s);
        }
        return out;
    }

    private int runJob(byte[] frame) throws IOException {
        DataInputStream in = new DataInputStream(new ByteArrayInputStream(frame));
        Path cwd = Path.of(readFieldString(in));
        if (!cwd.isAbsolute() || !Files.isDirectory(cwd)) {
            throw new IOException("invalid cwd: " + cwd);
        }
        int envCount = in.readInt();
        if (envCount < 0 || envCount > in.available() / 4) {
            throw new IOException("bad env count");
        }
        String envJavaHome = null;
        for (int i = 0; i < envCount; i++) {
            String pair = readFieldString(in);
            if (pair.startsWith("JAVA_HOME=")) {
                envJavaHome = pair.substring("JAVA_HOME=".length());
            }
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

        String prevJavaHome = System.getProperty("java.home");
        String effectiveJavaHome = effectiveJavaHome(envJavaHome, prevJavaHome);
        boolean switchedJavaHome = envJavaHome != null && !envJavaHome.isEmpty()
                && !Objects.equals(envJavaHome, prevJavaHome);
        if (switchedJavaHome) {
            System.setProperty("java.home", envJavaHome);
        }
        try {
            List<String> expanded = new ArrayList<>();
            expandParams(cwd, args, 0, new HashSet<>(), expanded);
            TurbineOptions opts = TurbineOptionsParser.parse(escapeForParser(expanded));
            if (!compileCached(cwd, opts, effectiveJavaHome)) {
                Main.compile(resolveOptions(cwd, opts));
            }
            return 0;
        } catch (TurbineError e) {
            System.err.println(e.getMessage());
            return 1;
        } catch (RuntimeException e) {
            if (USAGE_EXCEPTION.equals(e.getClass().getName())) {
                System.err.println(e.getMessage());
            } else {
                e.printStackTrace();
            }
            return 1;
        } catch (Throwable t) {
            t.printStackTrace();
            return 1;
        } finally {
            if (switchedJavaHome) {
                if (prevJavaHome == null) {
                    System.clearProperty("java.home");
                } else {
                    System.setProperty("java.home", prevJavaHome);
                }
            }
        }
    }

    private static String effectiveJavaHome(String envJavaHome, String propJavaHome) {
        if (envJavaHome != null && !envJavaHome.isEmpty()) return envJavaHome;
        if (propJavaHome != null && !propJavaHome.isEmpty()) return propJavaHome;
        String procEnv = System.getenv("JAVA_HOME");
        return (procEnv != null && !procEnv.isEmpty()) ? procEnv : null;
    }

    private static String readFieldString(DataInputStream in) throws IOException {
        int n = in.readInt();
        if (n < 0 || n > in.available()) throw new IOException("bad string length");
        byte[] buf = new byte[n];
        in.readFully(buf);
        return new String(buf, UTF_8);
    }

    private static final class Capture extends ByteArrayOutputStream {
        synchronized boolean needsNewline() { return count > 0 && buf[count - 1] != '\n'; }
        @Override public synchronized void write(int b) {
            if (count < MAX_FRAME) super.write(b);
        }
        @Override public synchronized void write(byte[] b, int off, int len) {
            if (len <= 0 || count >= MAX_FRAME) return;
            super.write(b, off, Math.min(len, MAX_FRAME - count));
        }
    }

    private void serve(boolean stats, boolean autoTrim) throws IOException {
        InputStream rawIn = System.in;
        PrintStream rawOut = System.out;
        PrintStream rawErr = System.err;
        DataInputStream in = new DataInputStream(rawIn);
        DataOutputStream wire = new DataOutputStream(new BufferedOutputStream(rawOut, IO_BUFFER_SIZE));
        Capture out = new Capture();
        Capture err = new Capture();
        System.setIn(new ByteArrayInputStream(new byte[0]));
        System.setOut(new PrintStream(out, true, UTF_8));
        System.setErr(new PrintStream(err, true, UTF_8));
        Runtime rt = autoTrim ? Runtime.getRuntime() : null;
        long trimThresh = 0L;
        long prevTot = 0L;
        int jobsSinceTrim = 0;
        if (rt != null) {
            long cacheBudget = cacheEnabled ? Math.min(jarCache.limit, 1L << 30) * 2L : 0L;
            long want = Math.max(256L << 20, cacheBudget);
            trimThresh = Math.min(want, rt.maxMemory());
            prevTot = rt.totalMemory();
        }

        try {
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
                    status = runJob(frame);
                } catch (IOException e) {
                    System.err.println("turbine worker: " + e);
                    status = 2;
                }
                System.out.flush();
                System.err.flush();
                String trailer = stats
                        ? "CACHE hits=" + jarCache.hits + " misses=" + jarCache.misses
                        + " evictions=" + jarCache.evictions + " bytes=" + jarCache.bytes
                        + " ctsym_hits=" + ctSymCache.hits + " ctsym_misses=" + ctSymCache.misses
                        + (astCacheEnabled
                                ? " ast_hits=" + astCache.hits + " ast_misses=" + astCache.misses
                                + " ast_evictions=" + astCache.evictions + " ast_bytes=" + astCache.bytes
                                : "")
                        + "\n"
                        : "";
                boolean newline = stats && err.needsNewline();
                if ((long) out.size() + err.size() + trailer.length() + (newline ? 1 : 0) > MAX_FRAME - 8) {
                    out.reset();
                    err.reset();
                    System.err.println("turbine worker: response exceeds 64 MiB");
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
        } finally {
            System.setIn(rawIn);
            System.setOut(rawOut);
            System.setErr(rawErr);
        }
    }

    public static void main(String[] args) throws IOException {
        boolean cacheEnabled = true;
        boolean astCacheEnabled = false;
        boolean stats = false;
        long maxMb = 128;
        long astMaxMb = 64;
        List<Integer> warmReleases = new ArrayList<>();
        Path readyFile = null;
        String usage = "usage: McjNosTurbineWorker [--warm-release N]... [--cache-max-mb N] "
                + "[--cache-jars] [--cache-asts] [--ast-cache-max-mb N] [--no-cache] "
                + "[--cache-stats] [--ready-file PATH]";
        for (int i = 0; i < args.length; i++) {
            switch (args[i]) {
                case "--cache-jars" -> cacheEnabled = true;
                case "--cache-asts" -> astCacheEnabled = true;
                case "--no-cache" -> {
                    cacheEnabled = false;
                    astCacheEnabled = false;
                }
                case "--cache-stats" -> stats = true;
                case "--cache-max-mb" -> {
                    if (++i >= args.length || (maxMb = Long.parseLong(args[i])) <= 0) {
                        throw new IllegalArgumentException(usage);
                    }
                }
                case "--ast-cache-max-mb" -> {
                    if (++i >= args.length || (astMaxMb = Long.parseLong(args[i])) <= 0) {
                        throw new IllegalArgumentException(usage);
                    }
                }
                case "--warm-release" -> {
                    if (++i >= args.length) throw new IllegalArgumentException(usage);
                    warmReleases.add(Integer.parseInt(args[i]));
                }
                case "--ready-file" -> {
                    if (++i >= args.length) throw new IllegalArgumentException(usage);
                    readyFile = Path.of(args[i]).toAbsolutePath();
                }
                default -> throw new IllegalArgumentException(usage);
            }
        }
        long limit = Math.multiplyExact(maxMb, 1L << 20);
        long astLimit = Math.multiplyExact(astMaxMb, 1L << 20);
        McjNosTurbineWorker worker = new McjNosTurbineWorker(
                cacheEnabled, limit, astCacheEnabled, astLimit);
        if (!warmReleases.isEmpty()) {
            String javaHome = effectiveJavaHome(null, System.getProperty("java.home"));
            if (javaHome == null && System.getProperty("turbine.ctSymPath") == null) {
                System.err.println("turbine worker: --warm-release skipped (JAVA_HOME not set)");
            } else {
                Path ctSym = locateCtSym(javaHome);
                for (int rel : warmReleases) {
                    worker.ctSymCache.bind(ctSym, rel, cacheEnabled);
                }
            }
        }
        if (readyFile != null) {
            Files.write(readyFile, new byte[0]);
        }
        worker.serve(stats, readyFile == null);
    }
}
