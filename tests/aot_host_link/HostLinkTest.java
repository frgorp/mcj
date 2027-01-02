package hostlink;

public class HostLinkTest {
    static {
        System.out.println("CLINIT");
    }

    public static native int add(int a, int b);
    public static native int extraMul(int a, int b);
    public static native int postInitArgc();

    public static void main(String[] args) {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < args.length; i++) {
            if (i > 0) sb.append(',');
            sb.append(args[i]);
        }
        System.out.println("MAIN sum=" + add(19, 23) + " mul=" + extraMul(6, 7) +
                           " post=" + postInitArgc() + " args=[" + sb + "]");
    }
}
