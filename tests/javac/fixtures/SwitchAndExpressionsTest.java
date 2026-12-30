public class SwitchAndExpressionsTest {
    enum Day { MON, TUE, WED, THU, FRI, SAT, SUN }

    static int denseInt(int x) {
        switch (x) {
            case -2: return 10;
            case -1: return 20;
            case 0: return 30;
            case 1: return 40;
            case 2: return 50;
            default: return -1;
        }
    }

    static int sparseInt(int x) {
        switch (x) {
            case Integer.MIN_VALUE: return 1;
            case -100000: return 2;
            case 100000: return 3;
            case Integer.MAX_VALUE: return 4;
            default: return 0;
        }
    }

    static int singleCase(int x) {
        switch (x) {
            case 42: return 99;
            default: return 0;
        }
    }

    static int stringHashSwitch(String s) {
        // "Aa" and "BB" have the exact same Java hashCode (2112)!
        return switch (s) {
            case "Aa" -> 1;
            case "BB" -> 2;
            case "gamma" -> 3;
            case "delta" -> 4;
            case "epsilon" -> 5;
            case "zeta", "eta" -> 6;
            default -> -1;
        };
    }

    static String smallStringSwitch(String s) {
        switch (s) {
            case "x": return "X";
            default: return "OTHER";
        }
    }

    static String enumSwitchExpr(Day d) {
        return switch (d) {
            case MON, TUE, WED, THU, FRI -> "work:" + d.ordinal();
            case SAT, SUN -> {
                String tag = "rest";
                yield tag + ":" + d.ordinal();
            }
        };
    }

    static int colonYieldExpr(int x) {
        return switch (x) {
            case 1:
                int t = 10;
                yield t + 5;
            case 2:
            case 3:
                yield x * 100;
            default:
                yield -9;
        };
    }

    static String nullSwitch(String s) {
        return switch (s) {
            case null -> "was-null";
            case "ok" -> "was-ok";
            default -> "other";
        };
    }

    static String nullDefaultSwitch(String s) {
        return switch (s) {
            case "a" -> "A";
            case null, default -> "ND";
        };
    }

    static int boxedSwitch(Integer x) {
        return switch (x) {
            case 10 -> 100;
            case 20 -> 200;
            default -> 0;
        };
    }

    static int throwArm(int x) {
        return switch (x) {
            case 1 -> 11;
            default -> throw new IllegalArgumentException("bad:" + x);
        };
    }

    public static void main(String[] args) {
        System.out.println(denseInt(-2) + "," + denseInt(0) + "," + denseInt(2) + "," + denseInt(9));
        System.out.println(sparseInt(Integer.MIN_VALUE) + "," + sparseInt(Integer.MAX_VALUE) + "," + sparseInt(0));
        System.out.println(singleCase(42) + "," + singleCase(7));
        System.out.println(stringHashSwitch("Aa") + "," + stringHashSwitch("BB") + "," + stringHashSwitch("zeta") + "," + stringHashSwitch("eta") + "," + stringHashSwitch("nope"));
        System.out.println(smallStringSwitch("x") + "," + smallStringSwitch("y"));
        for (Day d : Day.values()) System.out.println(enumSwitchExpr(d));
        System.out.println(colonYieldExpr(1) + "," + colonYieldExpr(2) + "," + colonYieldExpr(3) + "," + colonYieldExpr(9));
        System.out.println(nullSwitch(null) + "," + nullSwitch("ok") + "," + nullSwitch("z"));
        System.out.println(nullDefaultSwitch(null) + "," + nullDefaultSwitch("a") + "," + nullDefaultSwitch("z"));
        System.out.println(boxedSwitch(10) + "," + boxedSwitch(20) + "," + boxedSwitch(5));

        // Null switches without `case null` MUST throw NPE
        try { stringHashSwitch(null); System.out.println("FAIL"); } catch (NullPointerException e) { System.out.println("str-hash-npe"); }
        try { smallStringSwitch(null); System.out.println("FAIL"); } catch (NullPointerException e) { System.out.println("str-small-npe"); }
        try { enumSwitchExpr(null); System.out.println("FAIL"); } catch (NullPointerException e) { System.out.println("enum-npe"); }
        try { boxedSwitch(null); System.out.println("FAIL"); } catch (NullPointerException e) { System.out.println("box-npe"); }

        // Throw arm
        System.out.println(throwArm(1));
        try { throwArm(2); } catch (IllegalArgumentException e) { System.out.println(e.getMessage()); }

        // Char & arrow switch statement
        String out = "";
        char[] cs = {'a', 'b', 'c', 'z'};
        for (char c : cs) {
            switch (c) {
                case 'a', 'b' -> out += "AB";
                case 'c' -> out += "C";
                default -> out += "?";
            }
        }
        System.out.println(out);

        // Nested switch expression
        int nested = switch (2) {
            case 2 -> switch ("b") {
                case "a" -> 1;
                case "b" -> 22;
                default -> 0;
            };
            default -> -1;
        };
        System.out.println(nested);
    }
}
