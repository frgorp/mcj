import com.android.tools.r8.ArchiveClassFileProvider;
import com.android.tools.r8.ClassFileResourceProvider;
import com.android.tools.r8.D8;
import com.android.tools.r8.D8Command;
import com.android.tools.r8.JdkClassFileProvider;
import com.android.tools.r8.origin.Origin;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;

/**
 * One-shot native D8 launcher. Compile with d8.jar as in tests/nos/test_nos_aot.sh.
 * Without --checkpoint this is the ordinary D8 CLI. To cache a fixed library:
 * <pre>
 * mcj-nos checkpoint image --wait-stdin ready -- ./d8 --checkpoint ready --lib /abs/android.jar
 * printf '%s\n' '@args' | mcj-nos restore image --cwd out/debug
 * </pre>
 * The request names one UTF-8 D8 argument file (one argument per line), relative
 * to the restore directory. Omit the preloaded --lib from this file. Keep the
 * executable and library unchanged for the image lifetime. Each restore consumes
 * one request and exits; no worker, socket or JVM remains after checkpoint.
 */
public final class McjNosAotD8Zygote {
    public static void main(String[] args) throws Exception {
        if (args.length == 0 || !args[0].equals("--checkpoint")) {
            D8.main(args);
            return;
        }
        if (args.length != 4 || !args[2].equals("--lib"))
            throw new IllegalArgumentException("expected --checkpoint READY --lib ANDROID_JAR_OR_JDK");
        Path library = Path.of(args[3]).toRealPath();
        ClassFileResourceProvider provider = Files.isDirectory(library)
                ? JdkClassFileProvider.fromJdkHome(library) : new ArchiveClassFileProvider(library);
        if (provider.getClassDescriptors().isEmpty()) throw new IOException("empty D8 library: " + library);
        System.gc();
        Files.writeString(Path.of(args[1]), "ready\n");
        // The only checkpoint boundary. Do not cache job paths or parse any
        // arguments until the loader has installed the requested working dir.
        String request = new String(System.in.readAllBytes(), StandardCharsets.UTF_8).trim();
        if (!request.startsWith("@") || request.length() == 1 || request.indexOf('\n') >= 0)
            throw new IllegalArgumentException("expected @D8_ARGUMENT_FILE on stdin");
        var command = D8Command.parse(new String[]{request}, Origin.unknown());
        command.addLibraryResourceProvider(provider);
        D8.run(command.build());
    }
}
