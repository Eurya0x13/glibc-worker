"""Exercise the maximum static JNI parameter count without a checked-in argument list."""

from pathlib import Path
import sys


def generate(out):
    # Six explicit arguments fit in ARM64 GPRs. The final two values are
    # references, leaving 249 stack slots and eight bytes of alignment padding.
    ints = range(253)
    params = ", ".join(f"int p{i}" for i in ints)
    args = ", ".join(f"seed - {i}" for i in ints)
    java = f"""package probe.borrowed;
public final class StackArguments {{
  private static native Object check({params}, Object absent, Object last);
  public static void verify() {{
    Object marker = new Object();
    for (int seed = 0; seed < 2048; ++seed) {{
      if (check({args}, null, marker) != marker) throw new AssertionError(seed);
    }}
  }}
}}
"""
    params = ", ".join(f"jint p{i}" for i in ints)
    checks = "\n".join(f"  if (p{i} != p0 - {i}) return NULL;" for i in ints if i)
    native = f"""JNIEXPORT jobject JNICALL Java_probe_borrowed_StackArguments_check(
    JNIEnv *env, jclass cls, {params}, jobject absent, jobject last) {{
  if (!env || !cls || absent || p0 < 0 || p0 >= 2048) return NULL;
{checks}
  return last;
}}
"""
    (out / "StackArguments.java").write_text(java)
    (out / "stack-arguments.inc").write_text(native)


if __name__ == "__main__":
    generate(Path(sys.argv[1]))
