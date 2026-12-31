// Compile-only: check every JNI 1.8 function offset against each platform's real
// jni.h. JDK 17 appends GetModule; Android uses different struct tag names.
#include <jni.h>
#include <cstddef>
#include <type_traits>
using Env = std::remove_pointer_t<decltype(JNIEnv::functions)>;
using VM = std::remove_pointer_t<decltype(JavaVM::functions)>;

#ifdef HEADERS_ONLY
#define OFFSET(table, i) ((i) * sizeof(void*))
#else
#include "mcj_rt_jni.h"
static_assert(sizeof(mcj_jni::NativeTable) == 233 * sizeof(void*));
static_assert(sizeof(mcj_jni::InvokeTable) == 8 * sizeof(void*));
#define OFFSET(table, i) offsetof(mcj_jni::table, slots[i])
#endif
#define E(i, fn) static_assert(offsetof(Env, fn) == OFFSET(NativeTable, i), #fn)
#define V(i, fn) static_assert(offsetof(VM, fn) == OFFSET(InvokeTable, i), #fn)
V(3, DestroyJavaVM); V(4, AttachCurrentThread); V(5, DetachCurrentThread);
V(6, GetEnv); V(7, AttachCurrentThreadAsDaemon);
E(4, GetVersion); E(5, DefineClass); E(6, FindClass);
E(7, FromReflectedMethod); E(8, FromReflectedField); E(9, ToReflectedMethod);
E(10, GetSuperclass); E(11, IsAssignableFrom); E(12, ToReflectedField);
E(13, Throw); E(14, ThrowNew); E(15, ExceptionOccurred); E(16, ExceptionDescribe);
E(17, ExceptionClear); E(18, FatalError); E(19, PushLocalFrame); E(20, PopLocalFrame);
E(21, NewGlobalRef); E(22, DeleteGlobalRef); E(23, DeleteLocalRef); E(24, IsSameObject);
E(25, NewLocalRef); E(26, EnsureLocalCapacity); E(27, AllocObject); E(28, NewObject);
E(29, NewObjectV); E(30, NewObjectA); E(31, GetObjectClass); E(32, IsInstanceOf);
E(33, GetMethodID); E(94, GetFieldID); E(113, GetStaticMethodID); E(144, GetStaticFieldID);
#define CALL(i, name) E(i, name); E(i+1, name##V); E(i+2, name##A)
#define METHODS(i, type) \
    CALL(34+3*i, Call##type##Method); CALL(64+3*i, CallNonvirtual##type##Method); \
    CALL(114+3*i, CallStatic##type##Method)
#define VALUE(i, type) \
    METHODS(i, type); E(95+i, Get##type##Field); E(104+i, Set##type##Field); \
    E(145+i, GetStatic##type##Field); E(154+i, SetStatic##type##Field)
#define PRIM(i, type) \
    VALUE(i, type); E(174+i, New##type##Array); E(182+i, Get##type##ArrayElements); \
    E(190+i, Release##type##ArrayElements); E(198+i, Get##type##ArrayRegion); \
    E(206+i, Set##type##ArrayRegion)
VALUE(0, Object); PRIM(1, Boolean); PRIM(2, Byte); PRIM(3, Char); PRIM(4, Short);
PRIM(5, Int); PRIM(6, Long); PRIM(7, Float); PRIM(8, Double); METHODS(9, Void);
E(163, NewString); E(164, GetStringLength); E(165, GetStringChars); E(166, ReleaseStringChars);
E(167, NewStringUTF); E(168, GetStringUTFLength); E(169, GetStringUTFChars);
E(170, ReleaseStringUTFChars); E(171, GetArrayLength); E(172, NewObjectArray);
E(173, GetObjectArrayElement); E(174, SetObjectArrayElement); E(215, RegisterNatives);
E(216, UnregisterNatives); E(217, MonitorEnter); E(218, MonitorExit); E(219, GetJavaVM);
E(220, GetStringRegion); E(221, GetStringUTFRegion); E(222, GetPrimitiveArrayCritical);
E(223, ReleasePrimitiveArrayCritical); E(224, GetStringCritical); E(225, ReleaseStringCritical);
E(226, NewWeakGlobalRef); E(227, DeleteWeakGlobalRef); E(228, ExceptionCheck);
E(229, NewDirectByteBuffer); E(230, GetDirectBufferAddress); E(231, GetDirectBufferCapacity);
E(232, GetObjectRefType);
