import org.yaml.snakeyaml.Yaml;
import java.util.*;

public class SnakeYamlDriver {
    @SuppressWarnings("unchecked")
    public static void main(String[] args) {
        Yaml yaml = new Yaml();
        Map<String, Object> doc = yaml.load("project: mcj\nversion: 4\nfeatures:\n  - dex\n  - aot\n  - jar\n");
        System.out.println("project=" + doc.get("project"));
        System.out.println("version=" + doc.get("version"));
        List<Object> feats = (List<Object>) doc.get("features");
        System.out.println("features=" + feats);
    }
}
