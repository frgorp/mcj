public class TextBlocksAndLiteralsTest {
    static String escapeVis(String s) {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == '\n') sb.append("\\n");
            else if (c == '\r') sb.append("\\r");
            else if (c == '\t') sb.append("\\t");
            else if (c == ' ') sb.append('_');
            else sb.append(c);
        }
        return sb.toString();
    }

    public static void main(String[] args) {
        String tb1 = """
                hello
                  world
                """;
        String tb2 = """
                hello
                  world""";
        String tb3 = """
                alpha   
                beta  \s
                gamma \
                delta
                """;
        String tb4 = """
            line1

            line3
        """;
        String tb5 = """
                """;
        String tb6 = """
                one "two" ""three"" \"four\"
                """;
        String tb7 = """   
                trailing-ws-after-open
                """;

        System.out.println("tb1=" + escapeVis(tb1));
        System.out.println("tb2=" + escapeVis(tb2));
        System.out.println("tb3=" + escapeVis(tb3));
        System.out.println("tb4=" + escapeVis(tb4));
        System.out.println("tb5=" + escapeVis(tb5));
        System.out.println("tb6=" + escapeVis(tb6));
        System.out.println("tb7=" + escapeVis(tb7));

        // Numeric literals
        int bin = 0b1010_0101;
        int dec = 1_000_000;
        long hex = 0xCAFE_BABEL;
        int oct = 0_77;
        double d = 3.14_15;
        double hf = 0x1.8p3; // 1.5 * 8 = 12.0
        float hff = 0x1.0p-2f; // 0.25f
        System.out.println(bin + "," + dec + "," + hex + "," + oct + "," + d + "," + hf + "," + hff);

        // Chars & MUTF-8
        char c1 = 'é';
        char c2 = '\u03B1';
        char c3 = '\s';
        char c4 = '\0';
        System.out.println((int) c1 + "," + (int) c2 + "," + (int) c3 + "," + (int) c4);

        String nul = "a\0b\u0000c";
        System.out.println("nul-len=" + nul.length() + ",mid=" + (int) nul.charAt(1) + "," + (int) nul.charAt(3));

        String emoji = "\uD83D\uDE00";
        String emojiRaw = "😀";
        System.out.println("emoji-eq=" + emoji.equals(emojiRaw) + ",len=" + emojiRaw.length() + ",cp=" + emojiRaw.codePointAt(0));
    }
}
