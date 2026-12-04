package probe;

/** Shared bytecode source for the ART dex and the Android HotSpot class path. */
public final class ManagedExceptions {
  private static volatile int zero;
  private static volatile int[] missing;
  private static volatile int badIndex = 4;
  private static int calls;

  private ManagedExceptions() {}

  public static synchronized int[] run(int seed) {
    String name = System.getProperty("java.vm.name");
    int vm = "Dalvik".equals(name)                           ? 1
        : name.contains("OpenJDK") || name.contains("HotSpot") ? 2
                                                               : 0;
    int[] values = {seed, seed + 1};
    int divisions = 0, nulls = 0, bounds = 0, continued = seed;
    for (int i = 0; i < 32; i++) {
      try {
        int quotient = (seed + i) / zero;
        throw new AssertionError("Division unexpectedly returned " + quotient);
      } catch (ArithmeticException expected) {
        divisions++;
      }
      try {
        int length = missing.length;
        throw new AssertionError("Null reference unexpectedly returned " + length);
      } catch (NullPointerException expected) {
        nulls++;
      }
      try {
        int value = values[badIndex];
        throw new AssertionError("Invalid array index unexpectedly returned " + value);
      } catch (ArrayIndexOutOfBoundsException expected) {
        bounds++;
      }
      // This valid access and arithmetic must complete after all three catches.
      continued += values[i & 1] + i;
    }
    return new int[] {divisions, nulls, bounds, continued, ++calls, vm};
  }
}
