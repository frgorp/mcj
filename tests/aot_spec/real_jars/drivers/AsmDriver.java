import org.objectweb.asm.*;

public class AsmDriver {
    public static void main(String[] args) {
        // Generate a real JVM .class file in memory using OW2 ASM
        ClassWriter cw = new ClassWriter(0);
        cw.visit(Opcodes.V17, Opcodes.ACC_PUBLIC, "demo/Generated", null, "java/lang/Object", null);
        cw.visitField(Opcodes.ACC_PUBLIC | Opcodes.ACC_STATIC, "VALUE", "I", null, 42).visitEnd();
        MethodVisitor mv = cw.visitMethod(Opcodes.ACC_PUBLIC | Opcodes.ACC_STATIC, "add", "(II)I", null, null);
        mv.visitCode();
        mv.visitVarInsn(Opcodes.ILOAD, 0);
        mv.visitVarInsn(Opcodes.ILOAD, 1);
        mv.visitInsn(Opcodes.IADD);
        mv.visitInsn(Opcodes.IRETURN);
        mv.visitMaxs(2, 2);
        mv.visitEnd();
        cw.visitEnd();

        byte[] bytes = cw.toByteArray();
        System.out.println("bytesLen=" + bytes.length);

        // Parse it back with ASM ClassReader
        ClassReader cr = new ClassReader(bytes);
        cr.accept(new ClassVisitor(Opcodes.ASM9) {
            @Override
            public void visit(int version, int access, String name, String sig, String superName, String[] ifaces) {
                System.out.println("cls=" + name + " super=" + superName + " v=" + version);
            }
            @Override
            public FieldVisitor visitField(int access, String name, String desc, String sig, Object val) {
                System.out.println("field=" + name + ":" + desc + "=" + val);
                return null;
            }
            @Override
            public MethodVisitor visitMethod(int access, String name, String desc, String sig, String[] excs) {
                System.out.println("method=" + name + desc);
                return null;
            }
        }, 0);
    }
}
