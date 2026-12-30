public class ModernSwitch {
    enum Color { RED, GREEN, BLUE }

    sealed interface Shape permits Circle, Rect {}
    record Circle(int r) implements Shape {}
    record Rect(int w, int h) implements Shape {}

    static int switchString(String s) {
        return switch (s) {
            case "alpha" -> 1;
            case "beta", "gamma" -> 2;
            case "delta" -> 3;
            default -> -1;
        };
    }

    static String switchEnum(Color c) {
        return switch (c) {
            case RED -> "R";
            case GREEN -> "G";
            case BLUE -> "B";
        };
    }

    static String switchPattern(Object o) {
        return switch (o) {
            case null -> "null";
            case Integer i when i > 10 -> "big-int:" + i;
            case Integer i -> "int:" + i;
            case String s -> "str:" + s.length();
            case Circle(int r) -> "circle:" + r;
            case Rect(int w, int h) -> "rect:" + (w * h);
            default -> "other";
        };
    }

    public static void main(String[] args) {
        System.out.println("str:" + switchString("alpha") + "," + switchString("gamma") + "," + switchString("zzz"));
        System.out.println("enum:" + switchEnum(Color.RED) + switchEnum(Color.GREEN) + switchEnum(Color.BLUE));
        Object[] samples = { null, 5, 42, "hello", new Circle(7), new Rect(3, 4), 1.5 };
        for (Object x : samples) {
            System.out.println(switchPattern(x));
        }
    }
}
