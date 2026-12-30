public class ModernIndyConcat {
    static class Box {
        final String label;
        Box(String label) { this.label = label; }
        @Override public String toString() { return "Box[" + label + "]"; }
    }

    public static void main(String[] args) {
        boolean z = true;
        byte b = -42;
        short s = 1234;
        char c = 'Z';
        int i = Integer.MIN_VALUE;
        long j = Long.MAX_VALUE;
        float f = 3.5f;
        double d = -0.25;
        Object nul = null;
        Box box = new Box("ok");

        System.out.println("prims:" + z + "|" + b + "|" + s + "|" + c + "|" + i + "|" + j + "|" + f + "|" + d);
        System.out.println("refs:" + nul + "|" + box + "|esc:\u0001:\u0002");

        // Many arguments (>20) to stress StringConcatFactory recipe chunking
        String many = "a=" + 1 + ",b=" + 2 + ",c=" + 3 + ",d=" + 4 + ",e=" + 5
                    + ",f=" + 6 + ",g=" + 7 + ",h=" + 8 + ",i=" + 9 + ",j=" + 10
                    + ",k=" + 11 + ",l=" + 12 + ",m=" + 13 + ",n=" + 14 + ",o=" + 15;
        System.out.println(many);

        String acc = "";
        for (int k = 0; k < 5; k++) {
            acc = acc + "[" + k + "]";
        }
        System.out.println("loop:" + acc);
    }
}
