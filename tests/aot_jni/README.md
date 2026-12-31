# Native JNI smoke tests

Build `mcj`, then run `tests/aot_jni/run.sh --bench --require-ndk`. Set
`JAVA17_HOME` to a JDK 17 installation and `ANDROID_NDK_HOME` to NDK r27d if
not autodetected. `--jvm-only` verifies the C library on HotSpot independently;
omit `--bench` to skip timing. The Android check is a cross-compile, not an
on-device run.

The C library uses `javac -h` and the real JDK `jni.h`. The same class files
and library are exercised on HotSpot and AOT with both collectors. The ABI test
also checks each JNI 1.8 table offset against the Android ARM64 headers. The
benchmark separately times calling a bound native method and repeatedly
registering that method; they are different operations.

## AOT constraints

- Load only trusted libraries, using an absolute `System.load` path or a base
  name for `System.loadLibrary`. Standard JNI short and overload names and
  `JNI_OnLoad` registration are supported. Native code runs in-process.
- Class lookup is sealed. `DefineClass` sets `UnsupportedOperationException`.
  Calls and field access require emitted `McjMethodInfo`/`McjFieldInfo`; this
  does not give runtime-only standard-library builtins full JDK reflection.
  Primary input callbacks are retained with method shaking; use `--keep` for
  classes referenced only from C on the dependency classpath.
- Local references are scoped to the call or explicitly pushed frame. Promote
  references to globals before crossing threads. Attach native pthreads and
  detach before exit. The AOT process owns the VM, so `DestroyJavaVM` returns
  `JNI_ERR`; daemon and normal attachment have the same AOT process lifetime.
- Nonmoving objects make array elements and UTF-16 strings directly addressable.
  JNI modified UTF-8 is copied. As on the JVM, the owner of memory passed to
  `NewDirectByteBuffer` must keep it alive for the lifetime of all views.
