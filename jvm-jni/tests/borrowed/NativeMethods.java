package probe.borrowed;

public final class NativeMethods {
  private static final int DEEP_REENTRY = 24;
  private static final IllegalStateException LOAD_REJECTION =
      new IllegalStateException("Reject this JNI_OnLoad");
  private static boolean rejectLoad;
  private boolean collectDuringCallback;

  private NativeMethods() {}

  private static native long export(int base, long offset, double weight, long tp, int tid);
  private static native int registered(String value);
  private static native int hostOnly();
  private static native long scalar(long a, int b, long c, int d, long e, int f);
  private static native boolean verifyCurrentCpu();
  private static native Object shared(Object value);
  private static native String shared(String value);
  private static native Object echoForLoad(Object value);
  private static native double roundingProbe(boolean nested);

  private static double roundingCallback(double a, double b, boolean nested) {
    if (nested && checkRegistered() != 4) {
      throw new AssertionError("Nested rounding probe failed");
    }
    return a + b;
  }

  private static native int wide(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7,
      int a8, int a9, int a10, int a11, int a12, int a13, int a14, int a15, int a16, int a17,
      int a18, int a19, int a20, int a21, int a22, int a23, int a24, int a25, int a26, int a27,
      int a28, int a29, int a30, int a31, int a32, double weight, Object last);

  private static int wideCallback(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7,
      int a8, int a9, int a10, int a11, int a12, int a13, int a14, int a15, int a16, int a17,
      int a18, int a19, int a20, int a21, int a22, int a23, int a24, int a25, int a26, int a27,
      int a28, int a29, int a30, int a31, int a32, double weight, Object last) {
    int[] args = {a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16, a17,
        a18, a19, a20, a21, a22, a23, a24, a25, a26, a27, a28, a29, a30, a31, a32};
    for (int i = 0; i < args.length; ++i) {
      if (args[i] != i) {
        throw new AssertionError("Incorrect wide JNI argument " + i);
      }
    }
    if (weight != 2.5 || last != NativeMethods.class) {
      throw new AssertionError("Incorrect wide JNI tail");
    }
    return registered("wide");
  }

  private native long captureEntryReference();
  private native boolean compareSavedReference();
  private native int reenterWithReference(int depth);
  private native boolean deleteEntryReference();
  private native boolean retainThroughLocalFrame();
  private native Object roundtripCallbackLocals();
  private native int reenterWithArguments(Object kept, Object erased, Object absent, int depth);
  private native Object returnEntryArgument(Object kept, Object absent);
  private native Object mixedEntry(
      Object alias, int a, Object absent, double weight, long b, int c, Object last);
  private native boolean verifyWideLocalArguments(Object a0, Object a1, Object a2, Object a3,
      Object a4, Object a5, Object a6, Object a7, Object a8, Object a9, Object a10, Object a11,
      Object a12, Object a13, Object a14, Object a15, Object a16, Object a17, Object a18,
      Object a19, Object a20, Object a21, Object a22, Object a23, Object a24, Object a25,
      Object a26, Object a27, Object a28, Object a29, Object a30, Object a31, Object a32,
      Object a33, Object a34, Object a35);

  public static int checkRegistered() {
    return registered("abcd");
  }

  private int referenceCallback(int depth) {
    if (reenterWithReference(0) != 1) {
      throw new AssertionError("JNI did not complete the first reentrant command");
    }
    if (collectDuringCallback) {
      // Collect while a native receiver and its extra local remain live.
      System.gc();
    }
    if (depth == -2) {
      throw new IllegalArgumentException("Exception from reentrant JNI callback");
    }
    return reenterWithReference(depth);
  }

  private int argumentCallback(Object kept, Object erased, int depth) {
    return reenterWithArguments(kept, erased, null, depth);
  }

  private void expectStaleReference() {
    // Feeding retired handles to a stock VM is outside the JNI contract.
    if (Payload.guestJniMode() == 17) return;
    try {
      compareSavedReference();
      throw new AssertionError("A retired entry reference was accepted");
    } catch (IllegalStateException expected) {
      if (!expected.getMessage().contains("Stale or foreign JNI reference token")) {
        throw new AssertionError("Unexpected entry reference error", expected);
      }
    }
  }

  private void verifyEntryReferences() {
    long first = captureEntryReference();
    expectStaleReference();
    long second = captureEntryReference();
    expectStaleReference();
    if (first == 0 || second == 0 || (Payload.guestJniMode() != 17 && first == second)) {
      throw new AssertionError("Entry reference token was reused");
    }

    // Repeat after the first CallIntMethodA has populated the method cache.
    for (int pass = 0; pass < 2; pass++) {
      try {
        reenterWithReference(-1);
        throw new AssertionError("JNI swallowed the callback exception");
      } catch (IllegalArgumentException expected) {
        if (!"Exception from reentrant JNI callback".equals(expected.getMessage())) {
          throw expected;
        }
      }
      expectStaleReference();
    }

    if (reenterWithReference(6) != 7 || !retainThroughLocalFrame()) {
      throw new AssertionError("An outer entry reference did not survive nested JNI");
    }
    if (!deleteEntryReference()) {
      throw new AssertionError("Entry reference deletion failed");
    }
    expectStaleReference();
    if (reenterWithReference(2) != 3) {
      throw new AssertionError("JNI did not recover after rejecting a stale reference");
    }

    Object kept = new Object();
    Object erased = new Object();
    // On ARM64 the last reference is in x7. Cross a reference epoch lease
    // boundary while a null argument leaves a hole in the reference mask.
    for (int i = 0; i < 2048; i++) {
      Object last = (i & 1) == 0 ? kept : erased;
      if (mixedEntry(this, 17, null, 2.5, 0x100000001L, -7, last) != last) {
        throw new AssertionError("Mixed JNI register arguments changed at " + i);
      }
    }
    if (reenterWithArguments(kept, erased, null, DEEP_REENTRY) != DEEP_REENTRY + 1) {
      throw new AssertionError("Nested multi-argument JNI reference lifetime changed");
    }
    expectStaleReference();
    if (returnEntryArgument(kept, null) != kept) {
      throw new AssertionError("An incoming local could not be returned to Java");
    }
    expectStaleReference();
    if (roundtripCallbackLocals() != this) {
      throw new AssertionError("A callback local could not be promoted and returned");
    }
    expectStaleReference();
    if (!verifyWideLocalArguments(kept, erased, kept, erased, kept, erased, kept, erased, kept,
            erased, kept, erased, kept, erased, kept, erased, kept, erased, kept, erased, kept,
            erased, kept, erased, kept, erased, kept, erased, kept, erased, kept, erased, kept,
            erased, kept, erased)) {
      throw new AssertionError("Wide entry references did not stay on the calling carrier");
    }
    expectStaleReference();
  }

  private static void verifyTlsAdmission(String name) {
    try {
      System.loadLibrary(name);
      throw new AssertionError("Borrowed JNI accepted unsupported C++ TLS in " + name);
    } catch (UnsatisfiedLinkError expected) {
      if (!expected.getMessage().contains("C++ thread_local destructors")) {
        throw new AssertionError("Unexpected TLS admission result for " + name, expected);
      }
    }
  }

  private static void verifyOnLoad() {
    Object value = new Object();
    if (echoForLoad(value) != value) {
      throw new AssertionError("JNI_OnLoad did not return its reentrant reference");
    }
    if (rejectLoad) {
      throw LOAD_REJECTION;
    }
  }

  private static void verifyRejectedLoad() {
    rejectLoad = true;
    try {
      System.loadLibrary("borrowed_probe");
      throw new AssertionError("JNI_OnLoad with a pending exception was accepted");
    } catch (IllegalStateException failure) {
      if (failure != LOAD_REJECTION) {
        throw failure;
      }
    } finally {
      rejectLoad = false;
    }

    try {
      checkRegistered();
      throw new AssertionError("Rejected JNI_OnLoad left a native method registered");
    } catch (UnsatisfiedLinkError expected) {
      // The rejected image has no exported name for this registered method.
    }
  }

  private static long scalarCallback(int depth) {
    if (depth < 0) throw LOAD_REJECTION;
    if (depth > 0) return scalar(0, depth - 1, 0, 0, 0, 0);
    System.gc();
    return scalar(0x1234567800000000L, 1, 2, 4, 8, 16);
  }

  public static void checkPlatform(int tid) {
    try {
      hostOnly();
      throw new AssertionError("Missing Guest symbol unexpectedly resolved");
    } catch (UnsatisfiedLinkError expected) {
      // The class loader has only loaded the Guest image so far.
    }
    // Occupy every integer argument register and verify the full 64-bit result.
    for (int i = 0; i < 20000; i++) {
      long a = 0x8765432100000000L | i;
      long c = (long) i << 36;
      long e = 0x12345678abcdef01L - i;
      if (scalar(a, -i, c, i + 3, e, ~i) != (a ^ -i ^ c ^ (i + 3) ^ e ^ ~i)) {
        throw new AssertionError("Corrupt scalar native arguments or result");
      }
    }
    try {
      scalar(0, -1, 0, 0, 0, 0);
      throw new AssertionError("Missing exception from scalar callback");
    } catch (IllegalStateException expected) {
      if (expected != LOAD_REJECTION) throw expected;
    }
    if (scalar(0, 3, 0, 0, 0, 0) != 0x123456780000001fL) {
      throw new AssertionError("Nested scalar callback damaged the outer frame");
    }
    NativeMethods receiver = new NativeMethods();
    receiver.collectDuringCallback = true;
    if (receiver.reenterWithReference(1) != 2) {
      throw new AssertionError("Native receiver did not survive collection");
    }
    System.loadLibrary("borrowed_platform");
    System.loadLibrary("borrowed_platform");
    if (hostOnly() != tid || checkRegistered() != 4 || !verifyCurrentCpu()) {
      throw new AssertionError("Mixed Host and Guest native lookup failed");
    }
  }

  public static long exercise(String image, boolean absolute, long tp, int tid) {
    if (absolute) {
      System.load(image);
    } else {
      verifyRejectedLoad();
      System.loadLibrary("borrowed_probe");
    }

    if (checkRegistered() != 4) {
      throw new AssertionError("RegisterNatives dispatch failed");
    }
    Object token = new Object();
    String text = "descriptor";
    if (shared(token) != token || shared(text) != text) {
      throw new AssertionError("Overloaded JNI descriptor resolution failed");
    }
    if (!verifyCurrentCpu()) {
      throw new AssertionError("Guest sched_getcpu disagrees with getcpu on a borrowed thread");
    }
    verifyTlsAdmission("borrowed_tls_dtor");
    verifyTlsAdmission("borrowed_tls_parent");
    new NativeMethods().verifyEntryReferences();
    if ("aarch64".equals(System.getProperty("os.arch"))) {
      for (boolean nested : new boolean[] {false, true}) {
        double sum = roundingProbe(nested);
        if (sum != 0x1.0000000000001p0) {
          throw new AssertionError("Guest rounding leaked into Java, nested=" + nested
              + ", sum=" + Double.toHexString(sum));
        }
      }
    }
    if (wide(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23,
            24, 25, 26, 27, 28, 29, 30, 31, 32, 2.5, NativeMethods.class)
        != 4) {
      throw new AssertionError("Wide reentrant JNI call failed");
    }

    long first = export(10, 1000, 30.0, tp, tid);
    long second = export(10, 1000, 30.0, tp, tid);
    if (first != 1041 || second != 1042) {
      throw new AssertionError("Guest TLS state " + first + "/" + second);
    }
    return second;
  }
}
