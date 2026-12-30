public class MultiJarApp {
    static class BracketFormatter implements MultiJarLib.Formatter {
        @Override public String format(String s) { return "<" + s + ">"; }
    }
    public static void main(String[] args) {
        MultiJarLib.Formatter f = new BracketFormatter();
        System.out.println(f.format(MultiJarLib.join("mcj", "aot")) + ":" + MultiJarLib.MAGIC);
    }
}
