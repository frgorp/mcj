/**
 * Pure-JVMS/ART conformance entry point for ART 003-omnibus-opcodes.
 * Exercises all 13 opcode sub-suites (InstField, StaticField, IntMath, FloatMath,
 * Compare, Monitor, Switch, Array, Goto, MethodCall, Throw, InternedString, GenSelect)
 * while omitting Classes.checkCast (which asserts Dalvik-specific ClassCastException wording)
 * and UnresTest1/2 (which rely on javac_post.sh deleting UnresClass.class for VerifyError).
 */
public class OmnibusPureMain {
    public static void main(String[] args) {
        new InstField().run();
        StaticField.run();
        IntMath.run();
        FloatMath.run();
        Compare.run();
        Monitor.run();
        Switch.run();
        Array.run();
        Goto.run();
        MethodCall.run();
        Throw.run();
        InternedString.run();
        GenSelect.run();
        System.out.println("OmnibusPureDone!");
    }
}
