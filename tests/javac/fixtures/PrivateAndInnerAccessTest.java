public class PrivateAndInnerAccessTest {
    private int secret = 100;
    private int bump(int x) { return secret + x; }

    static class Base {
        private String who() { return "Base"; }
        String callWho() { return who(); }
        String greet() { return "hello-base"; }
    }

    static class Sub extends Base {
        // Does NOT override Base.who() because Base.who() is private!
        public String who() { return "Sub"; }
        @Override
        String greet() { return "hello-sub"; }

        class Nested {
            String superGreet() { return Sub.super.greet(); }
        }
    }

    class Helper {
        int readOuterPrivate(int d) {
            return bump(d) + secret;
        }
    }

    public static void main(String[] args) {
        Sub s = new Sub();
        Base b = s;
        // Both MUST call Base.who() (invokespecial), NOT Sub.who()!
        System.out.println("priv=" + b.callWho() + "," + s.callWho() + "," + s.who());
        System.out.println("outerSuper=" + s.new Nested().superGreet());
        PrivateAndInnerAccessTest p = new PrivateAndInnerAccessTest();
        System.out.println("innerPriv=" + p.new Helper().readOuterPrivate(7));
        // Anonymous class reading outer private method
        Runnable r = new Runnable() {
            public void run() { System.out.println("anonPriv=" + p.bump(23)); }
        };
        r.run();
    }
}
