import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;

/**
 * Verifies FR-36 piggyback checkpointing (--stdin-file) and restore-then-checkpoint chaining
 * on stock OpenJDK 17, including >128 KiB stdin payloads and --forbid-prefix checks.
 */
public final class ChainJvm {
    private static int stepCount = 0;
    private static String history = "";

    public static void main(String[] args) throws Exception {
        while (true) {
            BufferedReader in = new BufferedReader(new InputStreamReader(System.in, StandardCharsets.UTF_8));
            String tag = null;
            String ready = null;
            String leakFile = null;
            int payloadBytes = 0;
            String line;
            while ((line = in.readLine()) != null) {
                if ("END".equals(line)) break;
                if (line.startsWith("TAG=")) tag = line.substring(4);
                else if (line.startsWith("READY=")) ready = line.substring(6);
                else if (line.startsWith("LEAK=")) leakFile = line.substring(5);
                else if (line.startsWith("PAD=")) payloadBytes += line.length();
            }
            if (tag == null) System.exit(2);

            stepCount++;
            history = history.isEmpty() ? tag : (history + "->" + tag);
            long pid = Long.parseLong(Files.readSymbolicLink(Path.of("/proc/self")).toString());
            System.out.printf("CHAIN step=%d pid=%d history=%s pad=%d%n",
                              stepCount, pid, history, payloadBytes);
            System.out.flush();

            if (ready == null || ready.isEmpty()) {
                System.exit(0);
            }

            java.io.RandomAccessFile leaked = null;
            if (leakFile != null && !leakFile.isEmpty()) {
                leaked = new java.io.RandomAccessFile(leakFile, "r");
            }

            System.gc();
            Thread.sleep(30);
            Path rf = Path.of(ready);
            Path tmp = rf.resolveSibling(rf.getFileName().toString() + ".tmp");
            Files.writeString(tmp, "READY\n", StandardCharsets.UTF_8);
            Files.move(tmp, rf, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);

            // Keep leaked FD referenced across the next read(0) only when testing --forbid-prefix.
            if (leaked != null && leaked.length() < 0) System.err.println(leaked);
        }
    }
}
