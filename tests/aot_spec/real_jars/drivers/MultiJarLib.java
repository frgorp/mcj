public class MultiJarLib {
    public interface Formatter {
        String format(String s);
    }
    public static final int MAGIC = 42;
    public static String join(String a, String b) {
        return a + "::" + b;
    }
}
