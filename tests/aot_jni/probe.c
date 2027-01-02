// Use javac -h declarations and the JDK's C ABI; no mcj types or symbols.
#include "jni_Probe.h"
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "JNI check failed at %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

static JavaVM *vm;
static jobject saved;

static jint JNICALL registered(JNIEnv *e, jclass cls, jint x) {
    (void)e; (void)cls;
    return x + 1;
}

static jint JNICALL replacement(JNIEnv *e, jclass cls, jint x) {
    (void)e; (void)cls;
    return x + 2;
}
JNIEXPORT void JNICALL Java_jni_Probe_registerAgain(JNIEnv *e, jclass cls, jint count) {
    JNINativeMethod method = {"registered", "(I)I", (void *)replacement};
    for (jint i = 0; i < count; ++i) CHECK(!(*e)->RegisterNatives(e, cls, &method, 1));
}
JNIEXPORT void JNICALL Java_jni_Probe_unbind(JNIEnv *e, jclass cls) {
    CHECK(!(*e)->UnregisterNatives(e, cls));
}

static jint JNICALL instance(JNIEnv *e, jobject self, jint x) {
    jclass cls = (*e)->GetObjectClass(e, self);
    jfieldID id = (*e)->GetFieldID(e, cls, "value", "I");
    CHECK(id);
    return (*e)->GetIntField(e, self, id) + x;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *jvm, void *reserved) {
    JNIEnv *e = NULL;
    CHECK(!reserved && !vm);
    vm = jvm;
    CHECK((*vm)->GetEnv(vm, (void **)&e, JNI_VERSION_1_8) == JNI_OK && e);
    JavaVM *back = NULL;
    CHECK((*e)->GetJavaVM(e, &back) == JNI_OK && back == vm);
    jclass cls = (*e)->FindClass(e, "jni/Probe");
    CHECK(cls);
    JNINativeMethod methods[] = {
        {"registered", "(I)I", (void *)registered},
        {"instance", "(I)I", (void *)instance},
    };
    CHECK((*e)->RegisterNatives(e, cls, methods, 2) == JNI_OK);
    return JNI_VERSION_1_8;
}

// Short names, long signatures with escaped _ [ / ;, and narrow return values.
#define SIMPLE(ret, name, args, result) \
    JNIEXPORT ret JNICALL Java_jni_Probe_##name args { (void)e; (void)cls; return (result); }
SIMPLE(jint, caf_000e9, (JNIEnv *e, jclass cls, jint x), x + 1)
SIMPLE(jint, add, (JNIEnv *e, jclass cls, jint x, jint y), x + y)
SIMPLE(jint, over_1load__I, (JNIEnv *e, jclass cls, jint x), x * 2)
SIMPLE(jboolean, zero_1ov__, (JNIEnv *e, jclass cls), JNI_TRUE)
SIMPLE(jboolean, zero_1ov__J, (JNIEnv *e, jclass cls, jlong x), x == 7 ? JNI_TRUE : JNI_FALSE)
SIMPLE(jboolean, conflict_1ov, (JNIEnv *e, jclass cls), JNI_FALSE)
SIMPLE(jboolean, conflict_1ov__, (JNIEnv *e, jclass cls), JNI_TRUE)
SIMPLE(jboolean, conflict_1ov__J, (JNIEnv *e, jclass cls, jlong x), x == 7 ? JNI_TRUE : JNI_FALSE)
SIMPLE(jint, short_1bar, (JNIEnv *e, jclass cls, jint x), x + 10)
SIMPLE(jint, over_1load___3Ljava_lang_String_2, (JNIEnv *e, jclass cls, jobjectArray a),
       (*e)->GetArrayLength(e, a))
SIMPLE(jbyte, narrow__B, (JNIEnv *e, jclass cls, jbyte x), x)
SIMPLE(jshort, narrow__S, (JNIEnv *e, jclass cls, jshort x), x)
SIMPLE(jchar, narrow__C, (JNIEnv *e, jclass cls, jchar x), x)
SIMPLE(jboolean, flip, (JNIEnv *e, jclass cls, jboolean x), !x)
SIMPLE(jdouble, product, (JNIEnv *e, jclass cls, jfloat x, jdouble y), x * y)
SIMPLE(jfloat, half, (JNIEnv *e, jclass cls, jfloat x), x / 2)

JNIEXPORT jlong JNICALL Java_jni_Probe_sum(JNIEnv *e, jclass cls, jbyteArray bytes) {
    (void)cls;
    jsize len = (*e)->GetArrayLength(e, bytes);
    jbyte *p = (*e)->GetByteArrayElements(e, bytes, NULL);
    CHECK(p);
    jlong sum = 0;
    for (jsize i = 0; i < len; i++) sum += p[i];
    (*e)->ReleaseByteArrayElements(e, bytes, p, JNI_ABORT);
    return sum;
}

JNIEXPORT void JNICALL Java_jni_Probe_arrays(JNIEnv *e, jclass cls, jbyteArray bytes, jboolean aot) {
    CHECK(!aot || (*e)->GetVersion(e) == JNI_VERSION_1_8);
    jboolean copy = JNI_TRUE;
    jbyte *p = (*e)->GetPrimitiveArrayCritical(e, bytes, &copy);
    CHECK(p && (!aot || !copy) && p[1] == 2);
    p[1] = -7;
    (*e)->ReleasePrimitiveArrayCritical(e, bytes, p, 0);

#define ARRAY(Type, T, value) do { \
    T##Array a = (*e)->New##Type##Array(e, 3); \
    CHECK(a && (*e)->GetArrayLength(e, a) == 3); \
    T in = value, out[3]; \
    (*e)->Set##Type##ArrayRegion(e, a, 1, 1, &in); \
    copy = JNI_TRUE; \
    T *data = (*e)->Get##Type##ArrayElements(e, a, &copy); \
    CHECK(data && (!aot || !copy) && data[1] == in); \
    data[2] = in; \
    (*e)->Release##Type##ArrayElements(e, a, data, 0); \
    (*e)->Get##Type##ArrayRegion(e, a, 0, 3, out); \
    CHECK(out[0] == 0 && out[1] == in && out[2] == in); \
    (*e)->DeleteLocalRef(e, a); \
} while (0)
    ARRAY(Boolean, jboolean, JNI_TRUE);
    ARRAY(Byte, jbyte, -76);
    ARRAY(Char, jchar, 0xf123);
    ARRAY(Short, jshort, -29999);
    ARRAY(Int, jint, 1234567);
    ARRAY(Long, jlong, 0x123456789abcdefLL);
    ARRAY(Float, jfloat, -1.5f);
    ARRAY(Double, jdouble, 8.125);
    jobjectArray refs = (*e)->NewObjectArray(e, 2, cls, NULL);
    CHECK(refs && (*e)->GetObjectArrayElement(e, refs, 0) == NULL);
    jobject obj = (*e)->AllocObject(e, cls);
    CHECK(obj);
    (*e)->SetObjectArrayElement(e, refs, 1, obj);
    CHECK((*e)->IsSameObject(e, obj, (*e)->GetObjectArrayElement(e, refs, 1)));
}

JNIEXPORT jstring JNICALL Java_jni_Probe_strings(JNIEnv *e, jclass cls, jstring s, jboolean aot) {
    (void)cls;
    // Embedded NUL and a surrogate pair distinguish JNI modified UTF-8 from UTF-8.
    const char encoded[] = "A\xc0\x80\xce\xbb\xed\xa0\xbd\xed\xb8\x80";
    const jchar units[] = {'A', 0, 0x3bb, 0xd83d, 0xde00};
    CHECK((*e)->GetStringLength(e, s) == 5);
    CHECK((*e)->GetStringUTFLength(e, s) == (jsize)sizeof(encoded) - 1);
    jboolean copy = JNI_TRUE;
    const jchar *chars = (*e)->GetStringChars(e, s, &copy);
    CHECK(chars && (!aot || !copy) && !memcmp(chars, units, sizeof(units)));
    copy = JNI_TRUE;
    const jchar *critical = (*e)->GetStringCritical(e, s, &copy);
    CHECK(critical && (!aot || (!copy && critical == chars)));
    (*e)->ReleaseStringCritical(e, s, critical);
    jstring clone = (*e)->NewString(e, chars, 5);
    (*e)->ReleaseStringChars(e, s, chars);
    CHECK(clone);
    jchar region[2];
    char utf[5] = {0};
    (*e)->GetStringRegion(e, clone, 1, 2, region);
    (*e)->GetStringUTFRegion(e, clone, 1, 2, utf);
    CHECK(!memcmp(region, units + 1, sizeof(region)) && !memcmp(utf, encoded + 1, 4));
    copy = JNI_FALSE;
    const char *p = (*e)->GetStringUTFChars(e, clone, &copy);
    CHECK(p && (!aot || copy) && !strcmp(p, encoded));
    jstring back = (*e)->NewStringUTF(e, p);
    (*e)->ReleaseStringUTFChars(e, clone, p);
    return back;
}

static jdouble call_v(JNIEnv *e, jclass cls, jmethodID method, ...) {
    va_list args;
    va_start(args, method);
    jdouble result = (*e)->CallStaticDoubleMethodV(e, cls, method, args);
    va_end(args);
    return result;
}

JNIEXPORT jobject JNICALL Java_jni_Probe_objects(JNIEnv *e, jclass cls, jobject child) {
    CHECK((*e)->EnsureLocalCapacity(e, 16) == JNI_OK);
    CHECK((*e)->PushLocalFrame(e, 16) == JNI_OK);
    jclass sub = (*e)->GetObjectClass(e, child);
    CHECK((*e)->IsSameObject(e, (*e)->GetSuperclass(e, sub), cls));
    CHECK((*e)->IsAssignableFrom(e, sub, cls) && (*e)->IsInstanceOf(e, child, cls));
    jweak weak = (*e)->NewWeakGlobalRef(e, child);
    CHECK(weak && (*e)->IsSameObject(e, weak, child));
    (*e)->DeleteWeakGlobalRef(e, weak);
    jmethodID ctor = (*e)->GetMethodID(e, cls, "<init>", "(I)V");
    jmethodID plus = (*e)->GetMethodID(e, cls, "plus", "(I)I");
    jmethodID mix = (*e)->GetStaticMethodID(e, cls, "mix", "(JFD)D");
    CHECK(ctor && plus && mix);
    jobject obj = (*e)->NewObject(e, cls, ctor, 99);
    CHECK(obj && !(*e)->ExceptionCheck(e));
    CHECK((*e)->CallIntMethod(e, child, plus, 1) == 42 && !(*e)->ExceptionCheck(e));
    jvalue arg = {.i = 1};
    CHECK((*e)->CallNonvirtualIntMethodA(e, child, cls, plus, &arg) == 41 && !(*e)->ExceptionCheck(e));
    CHECK(call_v(e, cls, mix, (jlong)8, 1.5f, -2.5) == 4.25 && !(*e)->ExceptionCheck(e));
    jfieldID value = (*e)->GetFieldID(e, cls, "value", "I");
    jfieldID frac = (*e)->GetFieldID(e, cls, "fraction", "F");
    jfieldID ref = (*e)->GetFieldID(e, cls, "ref", "Ljava/lang/Object;");
    jfieldID stamp = (*e)->GetStaticFieldID(e, cls, "stamp", "J");
    jfieldID number = (*e)->GetStaticFieldID(e, cls, "number", "D");
    CHECK(value && frac && ref && stamp && number && (*e)->GetIntField(e, obj, value) == 99);
    jobject reflected = (*e)->ToReflectedMethod(e, cls, plus, JNI_FALSE);
    CHECK(reflected && (*e)->FromReflectedMethod(e, reflected) == plus);
    reflected = (*e)->ToReflectedMethod(e, cls, ctor, JNI_FALSE);
    CHECK(reflected && (*e)->FromReflectedMethod(e, reflected) == ctor);
    reflected = (*e)->ToReflectedField(e, cls, value, JNI_FALSE);
    CHECK(reflected && (*e)->FromReflectedField(e, reflected) == value);
    CHECK((*e)->MonitorEnter(e, obj) == JNI_OK);
    (*e)->SetIntField(e, obj, value, -17);
    (*e)->SetFloatField(e, obj, frac, 2.5f);
    (*e)->SetObjectField(e, obj, ref, child);
    (*e)->SetStaticLongField(e, cls, stamp, 0x123456789LL);
    (*e)->SetStaticDoubleField(e, cls, number, -0.25);
    CHECK((*e)->GetFloatField(e, obj, frac) == 2.5f);
    CHECK((*e)->IsSameObject(e, (*e)->GetObjectField(e, obj, ref), child));
    CHECK((*e)->GetStaticLongField(e, cls, stamp) == 0x123456789LL);
    CHECK((*e)->GetStaticDoubleField(e, cls, number) == -0.25);
    CHECK((*e)->MonitorExit(e, obj) == JNI_OK);
    return (*e)->PopLocalFrame(e, obj);
}

static void expect_exception(JNIEnv *e, const char *name) {
    CHECK((*e)->ExceptionCheck(e));
    jthrowable ex = (*e)->ExceptionOccurred(e);
    (*e)->ExceptionClear(e);
    CHECK(ex && !(*e)->ExceptionCheck(e));
    jclass expected = (*e)->FindClass(e, name);
    CHECK(expected && (*e)->IsInstanceOf(e, ex, expected));
}

JNIEXPORT void JNICALL Java_jni_Probe_exceptions(JNIEnv *e, jclass cls, jboolean aot) {
    jmethodID fail = (*e)->GetStaticMethodID(e, cls, "fail", "()V");
    CHECK(fail);
    (*e)->CallStaticVoidMethod(e, cls, fail);
    expect_exception(e, "java/lang/IllegalStateException");
    if (aot) {
        CHECK(!(*e)->DefineClass(e, "jni/Forbidden", NULL, NULL, 0));
        expect_exception(e, "java/lang/UnsupportedOperationException");
    }
}

JNIEXPORT void JNICALL Java_jni_Probe_raise(JNIEnv *e, jclass cls) {
    (void)cls;
    jclass ex = (*e)->FindClass(e, "java/lang/IllegalArgumentException");
    CHECK(ex && (*e)->ThrowNew(e, ex, "from native") == JNI_OK);
}

JNIEXPORT void JNICALL Java_jni_Probe_save(JNIEnv *e, jclass cls) {
    jmethodID ctor = (*e)->GetMethodID(e, cls, "<init>", "(I)V");
    CHECK(ctor);
    jvalue arg = {.i = 1234};
    jobject local = (*e)->NewObjectA(e, cls, ctor, &arg);
    CHECK(local && !(*e)->ExceptionCheck(e));
    saved = (*e)->NewGlobalRef(e, local);
    (*e)->DeleteLocalRef(e, local);
    CHECK(saved && (*e)->GetObjectRefType(e, saved) == JNIGlobalRefType);
}

JNIEXPORT jobject JNICALL Java_jni_Probe_take(JNIEnv *e, jclass cls) {
    (void)cls;
    jobject ref = (*e)->NewLocalRef(e, saved);
    (*e)->DeleteGlobalRef(e, saved);
    saved = NULL;
    return ref;
}

static void *worker(void *arg) {
    JNIEnv *e = NULL;
    CHECK((*vm)->GetEnv(vm, (void **)&e, JNI_VERSION_1_8) == JNI_EDETACHED);
    CHECK((*vm)->AttachCurrentThread(vm, (void **)&e, NULL) == JNI_OK && e);
    JNIEnv *other = NULL;
    CHECK((*vm)->GetEnv(vm, (void **)&other, JNI_VERSION_1_8) == JNI_OK && other == e);
    jclass cls = arg;
    jmethodID mix = (*e)->GetStaticMethodID(e, cls, "mix", "(JFD)D");
    CHECK(mix && call_v(e, cls, mix, (jlong)10, 0.5f, 4.0) == 12 && !(*e)->ExceptionCheck(e));
    CHECK((*vm)->DetachCurrentThread(vm) == JNI_OK);
    CHECK((*vm)->GetEnv(vm, (void **)&other, JNI_VERSION_1_8) == JNI_EDETACHED);
    CHECK((*vm)->AttachCurrentThreadAsDaemon(vm, (void **)&other, NULL) == JNI_OK && other);
    CHECK((*vm)->DetachCurrentThread(vm) == JNI_OK);
    return NULL;
}

JNIEXPORT void JNICALL Java_jni_Probe_thread(JNIEnv *e, jclass cls) {
    pthread_t t;
    jclass global = (*e)->NewGlobalRef(e, cls);
    CHECK(global && pthread_create(&t, NULL, worker, global) == 0);
    CHECK(pthread_join(t, NULL) == 0);
    (*e)->DeleteGlobalRef(e, global);
}

JNIEXPORT jobject JNICALL Java_jni_Probe_direct(JNIEnv *e, jclass cls, jobject buffer) {
    (void)cls;
    CHECK((*e)->GetDirectBufferCapacity(e, buffer) == 16);
    jbyte *p = (*e)->GetDirectBufferAddress(e, buffer);
    CHECK(p && p[3] == 42);
    p[3]++;
    jobject alias = (*e)->NewDirectByteBuffer(e, p + 2, 8);
    CHECK(alias && (*e)->GetDirectBufferAddress(e, alias) == p + 2);
    return alias;
}
