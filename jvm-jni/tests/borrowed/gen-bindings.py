"""Generate distinct JNI targets only for the borrowed registration benchmark."""

import sys
from pathlib import Path


def generate(out):
    # Exercise both the precompiled ARM64 stubs and overflow to libffi.
    count = 2048 + 64
    group = 32
    java = [
        "package probe.borrowed;",
        "public final class BindingTargets implements java.util.function.IntBinaryOperator {",
    ]
    native = []
    methods = []
    for i in range(count):
        java.append(f"  private static native int f{i}(int x);")
        native.append(
            f"static jint JNICALL target{i}(JNIEnv *e, jclass c, jint x) {{"
            f" (void)e; (void)c; return x + {i + 17}; }}"
        )
        methods.append(f'  {{"f{i}", "(I)I", (void *)target{i}}},')

    # Small switches avoid a giant Java method that cannot be JIT compiled.
    for block in range(count // group):
        java.append(f"  private static int call{block}(int n, int x) {{")
        java.append(f"    switch (n % {group}) {{")
        for index in range(group):
            java.append(f"      case {index}: return f{block * group + index}(x);")
        java.extend(["      default: throw new AssertionError(n);", "    }", "  }"])
    java.append("  public int applyAsInt(int n, int x) {")
    java.append(f"    switch (n / {group}) {{")
    for block in range(count // group):
        java.append(f"      case {block}: return call{block}(n, x);")
    java.extend(["      default: throw new AssertionError(n);", "    }", "  }", "}"])
    native.extend(["static const JNINativeMethod targets[] = {", *methods, "};"])
    (out / "BindingTargets.java").write_text("\n".join(java) + "\n")
    (out / "binding-targets.inc").write_text("\n".join(native) + "\n")


if __name__ == "__main__":
    generate(Path(sys.argv[1]))
