public class AssertDisabledTest {
    static boolean sideEffect = false;
    static boolean boom() { sideEffect = true; return false; }

    public static void main(String[] args) {
        assert false : "should not throw without -ea";
        assert boom() : "should not evaluate without -ea";
        System.out.println("ok:sideEffect=" + sideEffect);
    }
}
