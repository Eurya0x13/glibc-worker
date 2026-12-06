"""Generate a VM-limit handoff fixture shared by the standalone ABI tests."""

import argparse
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    out = parser.parse_args().output

    # Only static methods can use all 255 parameter slots.
    count = 251
    ints = range(count)
    descriptor = "(" + "I" * count + "JD)I"
    long_type = "LongType" + "A" * 215
    long_descriptor = (
        f"(Lconformance/HandoffCapacity${long_type};)Ljava/lang/Object;"
    )
    assert len(long_descriptor) > 255
    java_params = ", ".join(
        [*(f"int a{i}" for i in ints), "long wide", "double weight"]
    )
    java_args = ", ".join([*(str(i) for i in ints), "0x123456789L", "2.5"])
    java_check = " || ".join(f"a{i} != {i}" for i in ints)
    methods = "\n".join(
        f"  private static native int member{i}(int value);" for i in range(64)
    )
    checks = "\n".join(
        f'    if (member{i}({i}) != {i}) throw new AssertionError("member {i}");'
        for i in range(64)
    )
    java = f"""package conformance;
public final class HandoffCapacity {{
{methods}
  private static native int wide({java_params});
  private static int receiver({java_params}) {{
    if ({java_check} || wide != 0x123456789L || weight != 2.5)
      throw new AssertionError("wide JNI arguments");
    return member0(17);
  }}

  static final class {long_type} {{}}
  private static native Object echo({long_type} value);
  private static native boolean reflected(java.lang.reflect.Method method);

  public static void verify() throws Exception {{
{checks}
    if (wide({java_args}) != 17) throw new AssertionError("wide JNI reentry");
    {long_type} value = new {long_type}();
    if (echo(value) != value) throw new AssertionError("long JNI binding descriptor");
    if (!reflected(HandoffCapacity.class.getDeclaredMethod("echo", {long_type}.class)))
      throw new AssertionError("long reflected JNI descriptor");
  }}
}}
"""
    c_params = ", ".join(f"jint a{i}" for i in ints)
    c_args = ", ".join(f"{{.i = a{i}}}" for i in ints)
    entries = "\n".join(
        f'    {{"member{i}", "(I)I", capacity_int}},' for i in range(64)
    )
    native = f"""
static char capacity_wide_descriptor[] = "{descriptor}";
static char capacity_long_descriptor[] = "{long_descriptor}";

static jint capacity_int(JNIEnv *e, jclass cls, jint value) {{
  (void)e;
  (void)cls;
  return value;
}}

static jobject capacity_echo(JNIEnv *e, jclass cls, jobject value) {{
  (void)e;
  (void)cls;
  return value;
}}

static jboolean capacity_reflected(JNIEnv *e, jclass cls, jobject member) {{
  (void)cls;
  return (*e)->FromReflectedMethod(e, member) != NULL;
}}

static jint capacity_wide(JNIEnv *e, jclass cls, {c_params},
                         jlong wide, jdouble weight) {{
  jmethodID receiver =
      (*e)->GetStaticMethodID(e, cls, "receiver", capacity_wide_descriptor);
  if (!receiver) {{
    return JNI_ERR;
  }}

  jvalue args[] = {{{c_args}, {{.j = wide}}, {{.d = weight}}}};
  return (*e)->CallStaticIntMethodA(e, cls, receiver, args);
}}

static jint register_handoff_capacity(JNIEnv *e) {{
  jclass cls = (*e)->FindClass(e, "conformance/HandoffCapacity");
  if (!cls) {{
    return JNI_ERR;
  }}

  const JNINativeMethod methods[] = {{
{entries}
    {{"wide", capacity_wide_descriptor, capacity_wide}},
    {{"echo", capacity_long_descriptor, capacity_echo}},
    {{"reflected", "(Ljava/lang/reflect/Method;)Z", capacity_reflected}},
  }};
  jint status = (*e)->RegisterNatives(e, cls, methods, sizeof methods / sizeof *methods);
  (*e)->DeleteLocalRef(e, cls);
  return status;
}}
"""
    java_dir = out / "java/conformance"
    java_dir.mkdir(parents=True, exist_ok=True)
    (java_dir / "HandoffCapacity.java").write_text(java)
    (out / "handoff_capacity.inc").write_text(native)


if __name__ == "__main__":
    main()
