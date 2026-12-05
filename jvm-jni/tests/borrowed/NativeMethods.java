package probe.borrowed;

public final class NativeMethods {
  private NativeMethods() {}

  private static native long export(int base, long offset, double weight, long tp, int tid);
  private static native int registered(String value);

  public static int checkRegistered() {
    return registered("abcd");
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
    long first = export(10, 1000, 30.0, tp, tid);
    long second = export(10, 1000, 30.0, tp, tid);
    if (first != 1041 || second != 1042) {
      throw new AssertionError("Guest TLS state " + first + "/" + second);
    }
    return second;
  }
}
