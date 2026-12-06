package probe.borrowed;

public final class NativeMethods {
  private NativeMethods() {}

  private static native long export(int base, long offset, double weight, long tp, int tid);
  private static native int registered(String value);

  private native long captureEntryReference();
  private native boolean compareSavedReference();
  private native int reenterWithReference(int depth);
  private native boolean deleteEntryReference();
  private native boolean retainThroughLocalFrame();
  private native Object roundtripCallbackLocals();
  private native int reenterWithArguments(Object kept, Object erased, Object absent, int depth);
  private native Object returnEntryArgument(Object kept, Object absent);

  public static int checkRegistered() {
    return registered("abcd");
  }

  private int referenceCallback(int depth) {
    if (reenterWithReference(0) != 1) {
      throw new AssertionError("JNI did not complete the first reentrant command");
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
    if (first == 0 || second == 0 || first == second) {
      throw new AssertionError("Entry reference token was reused");
    }

    try {
      reenterWithReference(-1);
      throw new AssertionError("JNI swallowed the callback exception");
    } catch (IllegalArgumentException expected) {
      if (!"Exception from reentrant JNI callback".equals(expected.getMessage())) {
        throw expected;
      }
    }
    expectStaleReference();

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
    if (reenterWithArguments(kept, erased, null, 6) != 7) {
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
  }

  public static long exercise(String image, boolean absolute, long tp, int tid) {
    if (absolute) {
      System.load(image);
    } else {
      System.loadLibrary("borrowed_probe");
    }

    if (checkRegistered() != 4) {
      throw new AssertionError("RegisterNatives dispatch failed");
    }
    new NativeMethods().verifyEntryReferences();

    long first = export(10, 1000, 30.0, tp, tid);
    long second = export(10, 1000, 30.0, tp, tid);
    if (first != 1041 || second != 1042) {
      throw new AssertionError("Guest TLS state " + first + "/" + second);
    }
    return second;
  }
}
