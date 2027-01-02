package hostlink;

import java.lang.invoke.MethodHandles;

public class DefineClassTest {
    static class MyLoader extends ClassLoader {
        Class<?> define(String name, byte[] bytes) {
            return defineClass(name, bytes, 0, bytes.length);
        }
    }

    @FunctionalInterface
    interface Definer {
        Class<?> apply(byte[] bytes) throws Exception;
    }

    public static void main(String[] args) throws Exception {
        String mode = args.length > 0 ? args[0] : "skip";
        if ("skip".equals(mode)) {
            if (args.length > 10) {
                new MyLoader().define("X", new byte[0]);
            }
            System.out.println("DEFINE_SKIP_OK");
            return;
        }
        if ("catch-cl".equals(mode)) {
            try {
                Class<?> c = new MyLoader().define("X", new byte[0]);
                System.out.println("UNEXPECTED:" + c);
                System.exit(2);
            } catch (UnsupportedOperationException e) {
                if (e.getMessage() == null || !e.getMessage().contains("defineClass")) {
                    System.out.println("BAD_MSG:" + e.getMessage());
                    System.exit(3);
                }
                System.out.println("DEFINE_CL_CAUGHT_OK");
            }
            return;
        }
        if ("catch-mh".equals(mode)) {
            try {
                Class<?> c = MethodHandles.lookup().defineClass(new byte[0]);
                System.out.println("UNEXPECTED:" + c);
                System.exit(2);
            } catch (UnsupportedOperationException e) {
                if (e.getMessage() == null || !e.getMessage().contains("defineClass")) {
                    System.out.println("BAD_MSG:" + e.getMessage());
                    System.exit(3);
                }
                System.out.println("DEFINE_MH_CAUGHT_OK");
            }
            return;
        }
        if ("catch-hidden".equals(mode)) {
            try {
                Object c = MethodHandles.lookup().defineHiddenClass(new byte[0], true);
                System.out.println("UNEXPECTED:" + c);
                System.exit(2);
            } catch (UnsupportedOperationException e) {
                System.out.println("DEFINE_HIDDEN_CAUGHT_OK");
            }
            return;
        }
        if ("catch-mr".equals(mode)) {
            Definer d = MethodHandles.lookup()::defineClass;
            try {
                Class<?> c = d.apply(new byte[0]);
                System.out.println("UNEXPECTED:" + c);
                System.exit(2);
            } catch (UnsupportedOperationException e) {
                System.out.println("DEFINE_MR_CAUGHT_OK");
            }
            return;
        }
        if ("uncaught".equals(mode)) {
            new MyLoader().define("X", new byte[0]);
            System.out.println("UNEXPECTED_NO_THROW");
            System.exit(2);
        }
        throw new IllegalArgumentException("unknown mode: " + mode);
    }
}
