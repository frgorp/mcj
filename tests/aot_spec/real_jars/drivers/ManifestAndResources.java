import java.io.*;
import java.nio.charset.StandardCharsets;
import java.util.Properties;

// Decoy main class sorted alphabetically before ManifestAndResources!
// Ensures `mcj aot app.jar` honors META-INF/MANIFEST.MF Main-Class rather than first-class-with-main.
class AAADecoyMain {
    public static void main(String[] args) {
        System.out.println("WRONG_DECOY_MAIN");
    }
}

public class ManifestAndResources {
    public static void main(String[] args) throws Exception {
        try (InputStream is = ManifestAndResources.class.getResourceAsStream("/data/config.properties")) {
            if (is == null) {
                System.out.println("MISSING_PROPS");
                return;
            }
            Properties p = new Properties();
            p.load(is);
            System.out.println("app=" + p.getProperty("app.name") + ",ver=" + p.getProperty("app.version"));
        }
        try (InputStream is = ManifestAndResources.class.getClassLoader().getResourceAsStream("data/greeting.txt")) {
            if (is == null) {
                System.out.println("MISSING_GREETING");
                return;
            }
            byte[] buf = is.readAllBytes();
            System.out.println("greeting=" + new String(buf, StandardCharsets.UTF_8).trim());
        }
    }
}
