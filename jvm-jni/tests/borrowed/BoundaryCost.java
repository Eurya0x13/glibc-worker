package probe.borrowed;

import java.nio.ByteBuffer;
import java.util.Arrays;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Phaser;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.IntBinaryOperator;
import java.util.function.IntToLongFunction;

public final class BoundaryCost {
  private static native int threadId();
  private static native long environment();
  private static native boolean virtualThread(Thread thread);
  private static native boolean checkVersions(int expected);
  private static native long utfLengthAsLong(String text);
  private static native int checkMatrix();
  private static native int registerEcho(Class<?> owner, boolean register);
  private static native int registerTargets(Class<?> owner, boolean register);
  private static native Object classModule();
  private static native boolean monitorPair(Object lock, boolean fail);
  private static native Throwable capture(Throwable value);
  private native boolean verifyInvocations(Object value);
  private native boolean verifyCritical(byte[] source, byte[] destination);
  private static native Object echoTail(Object first, long wide, Object absent, int value,
      byte[] bytes, Object last);
  private native double registerMix(int i, float a, double b, Object value, float c, long wide,
      double d, float e, double f, int j, float g, double h, Object absent, Object last);
  private static native long stackWord(int a, int b, int c, int d, int e, int f, long last);
  private static synchronized native Object stackLocked(int a, int b, int c, int d, int e,
      int f, Object last, Throwable pending);
  private static native double stackDouble(double a, double b, double c, double d, double e,
      double f, double g, double h, double last);
  private static native Object stackMix(int a, int b, int c, int d, int e, int f,
      float g, double h, float i, double j, float k, double l, float m, double n,
      int depth, float fraction, Object absent, long wide, char ch, double exact, boolean flag,
      byte small, short signed, Object value, Throwable failure);
  private static native boolean initializeCalls();
  private static native long staticCall(int value);
  private static native long staticCallV(int value);
  private native int varargCall(int value);
  private native Object nonvirtualCall(Class<?> owner, Object value);
  private native long handleBits(boolean copy);
  private native Object roundTripHandles(Object value);
  private static native int scalar(int value);
  private static native int scalarLong(long value);
  private static native double fraction(double value);
  private static native long mixed(
      int value, long number, float weight, double offset, long address, Object reference);
  private static native boolean reference(Object value);
  private static native int array(byte[] buffer, int size);
  private static native int elements(byte[] buffer);
  private static native long address(ByteBuffer buffer);
  private static native int tls(int value);
  private static native int version();
  private static native boolean exceptionPending();
  private static native int localFrame(int value);
  private native int reenter(int depth);
  private native long readField();
  private native void writeField(long value);
  private static int staticNumber;
  private static native boolean initializeData();
  private static native int readStatic();
  private static native void writeStatic(int value);
  private static native int readRegion(int[] src);
  private static native void writeRegion(int[] dst, int value);
  private static native int getInts(int[] src, int start, int count, ByteBuffer owner, long addr);
  private static native void setInts(int[] dst, int start, int count, ByteBuffer owner, long addr,
      int value);
  private static native void recommitInts(int[] array, long pointer);
  private static native int intElements(int[] src);
  private static native boolean editInts(int[] dst, int last, int value);
  private static native long holdInts(int[] array, int value);
  private static native int returnInts(int[] array, long pointer, boolean abort, Throwable pending);
  private static native Object readObject(Object[] src);
  private static native void writeObject(Object[] dst, Object value);
  private static native int textLength(String text);
  private static native int textBytes(String text);
  private static native int textRegion(String text);
  private static native int textChars(String text);
  private static native int textCritical(String text);
  private static native boolean textUtf(String text);
  private static native String makeText();
  private static native int referenceKind(Object value, boolean weak);
  private static native Class<?> stringClass();
  private static native boolean isString(Object value, Class<?> type);
  private static native byte[] makeBytes(int size);
  private native int criticalPair(byte[] src, byte[] dst, boolean positions);
  private native boolean initialize();
  private native boolean startWorker(boolean verify, ThreadGroup group);
  private boolean expectPeer;
  private ThreadGroup expectedGroup;

  private boolean workerEnvironment(long candidate, boolean daemon) {
    Thread current = Thread.currentThread();
    return Payload.matchesHostEnv(candidate) == expectPeer
        && current.isDaemon() == daemon && current.getName().equals("gw-peer")
        && (expectedGroup == null || current.getThreadGroup() == expectedGroup);
  }
  private native long[] finishWorker();

  private volatile boolean workerDone;
  private long fieldValue;
  private long outputPosition;

  private int callback(int depth) {
    if (depth < 0) {
      throw new IllegalArgumentException("negative callback depth");
    }
    return depth == 0 ? 1 : reenter(depth);
  }

  private static long widen(int i) {
    return 0x100000000L + i;
  }

  private int increment(int i) {
    return i + 1;
  }

  private Object identity(Object value) {
    return value;
  }

  private int workerCallback(int sequence) {
    if (sequence == 999) {
      workerDone = true;
    }
    return sequence + 1;
  }

  private static volatile long checkedResult;

  private static void verifyThread(String side) {
    int host = Payload.hostTid();
    int guest = threadId();
    if (host != guest) {
      throw new AssertionError(side + " changed thread, host=" + host + ", native=" + guest);
    }
    System.out.println("BOUNDARY_TID," + side + "," + host + "," + guest);
  }

  private static long run(IntToLongFunction call, IntToLongFunction expected, int count) {
    long sum = 0;
    for (int i = 0; i < count; i++) {
      long value = call.applyAsLong(i);
      if (value != expected.applyAsLong(i)) {
        throw new AssertionError("Invalid boundary result at " + i + ", value=" + value);
      }
      sum += value;
    }
    checkedResult = sum;
    return sum;
  }

  private static void sample(String side, String operation, IntToLongFunction call,
      IntToLongFunction expected, boolean longBatches) {
    sample(side, operation, call, expected, longBatches, false);
  }

  private static void sample(String side, String operation, IntToLongFunction call,
      IntToLongFunction expected, boolean longBatches, boolean focused) {
    sample(side, operation, call, expected, longBatches, focused, Integer.MAX_VALUE);
  }

  private static void sample(String side, String operation, IntToLongFunction call,
      IntToLongFunction expected, boolean longBatches, boolean focused, int limit) {
    boolean profiled = Payload.boundaryMetrics(side, operation, true);
    String arch = System.getProperty("os.arch");
    int focusedSize = Math.min(limit, arch.equals("aarch64") ? 100000 : 10000);
    int[] sizes = focused ? new int[] {focusedSize}
        : profiled        ? new int[] {10000}
        : longBatches     ? new int[] {10000, 100000, 1000000}
                          : new int[] {10000, 100000};
    long[] before = new long[3];
    long[] after = new long[3];
    for (int size : sizes) {
      run(call, expected, size);
      if (profiled
          && (!Payload.boundaryMetrics(side, operation + "-warmup", false)
              || !Payload.boundaryMetrics(side, operation, true))) {
        throw new AssertionError("Bridge diagnostic warmup snapshot failed");
      }
      int batches = profiled ? 3 : focused ? 7 : 11;
      for (int batch = 1; batch <= batches; batch++) {
        Payload.boundaryUsage(before);
        long wall = System.nanoTime();
        long sum = run(call, expected, size);
        wall = System.nanoTime() - wall;
        Payload.boundaryUsage(after);
        // Native loader diagnostics share this fd. Build the row before writing it.
        System.out.println("BOUNDARY," + side + "," + operation + "," + batch + "," + size
            + "," + wall + "," + (after[0] - before[0]) + "," + (after[1] - before[1])
            + "," + (after[2] - before[2]) + "," + sum);
      }
    }
    if (profiled && !Payload.boundaryMetrics(side, operation, false)) {
      throw new AssertionError("Bridge diagnostic snapshot failed");
    }
  }

  private static void parallelBatch(String side, int count, int trial) throws Exception {
    int calls = 10000;
    Thread[] threads = new Thread[count];
    Throwable[] failures = new Throwable[count];
    long[] cpu = new long[count];
    CountDownLatch warm = new CountDownLatch(count);
    CountDownLatch start = new CountDownLatch(1);
    CountDownLatch finished = new CountDownLatch(count);
    for (int i = 0; i < count; i++) {
      final int slot = i;
      threads[i] = new Thread(() -> {
        try {
          BoundaryCost fixture = new BoundaryCost();
          verifyThread(side);
          run(n -> fixture.reenter(4), n -> 5, calls);
          warm.countDown();
          if (!start.await(15, TimeUnit.SECONDS)) {
            throw new AssertionError("Timed out waiting for concurrent measurement start");
          }
          long[] before = new long[3];
          long[] after = new long[3];
          Payload.boundaryUsage(before);
          run(n -> fixture.reenter(4), n -> 5, calls);
          Payload.boundaryUsage(after);
          cpu[slot] = after[0] - before[0];
        } catch (Throwable error) {
          failures[slot] = error;
        } finally {
          finished.countDown();
        }
      }, "boundary-carrier-" + i);
      threads[i].start();
    }

    boolean ready = warm.await(15, TimeUnit.SECONDS);
    long time = System.nanoTime();
    start.countDown();
    if (!finished.await(15, TimeUnit.SECONDS)) {
      throw new AssertionError("Concurrent JNI did not finish");
    }
    long wall = System.nanoTime() - time;
    for (Thread thread : threads) {
      thread.join();
    }
    for (Throwable failure : failures) {
      if (failure != null) {
        throw new AssertionError("Concurrent JNI failed", failure);
      }
    }
    if (!ready) {
      throw new AssertionError("Concurrent JNI warmup did not finish");
    }
    System.out.println("BOUNDARY_PARALLEL," + side + "," + trial + "," + count + ","
        + (count * calls) + "," + wall + "," + Arrays.stream(cpu).sum());
  }

  public static void measureParallel(String image, String side) throws Exception {
    System.load(image);
    if (!new BoundaryCost().initialize()) {
      throw new AssertionError("Callback initialization failed");
    }
    for (int trial = 0; trial < 10; trial++) {
      parallelBatch(side, trial % 2 == 0 ? 1 : 4, trial);
      parallelBatch(side, trial % 2 == 0 ? 4 : 1, trial);
    }
  }

  public static void measureSwitch(String image, String side) {
    System.load(image);
    verifyThread(side);
    BoundaryCost fixture = new BoundaryCost();
    if (!fixture.initialize()) {
      throw new AssertionError("Callback initialization failed");
    }
    try {
      fixture.reenter(-1);
      throw new AssertionError("Expected callback exception");
    } catch (IllegalArgumentException expected) {
      if (!"negative callback depth".equals(expected.getMessage())) {
        throw expected;
      }
    }

    int jniVersion = version();
    byte[] bytes = new byte[4096];
    Arrays.fill(bytes, (byte) 37);
    sample(side, "int", i -> scalar(i), i -> i + 1, false, true);
    sample(side, "long_to_int", i -> scalarLong((long) i << 32), i -> i + 1, false, true);
    sample(side, "reverse", i -> version(), i -> jniVersion, false, true);
    sample(side, "exception_check", i -> exceptionPending() ? 1 : 0, i -> 0, false, true);
    sample(side, "array4096", i -> array(bytes, bytes.length), i -> 74, false, true);
    byte[] small = new byte[128];
    Arrays.fill(small, (byte) 37);
    sample(side, "elements128", i -> elements(small), i -> 74, false, true);
    sample(side, "reentry4", i -> fixture.reenter(4), i -> 5, false, true);
  }

  private boolean testBoolean;
  private byte testByte;
  private char testChar;
  private short testShort;
  private int testInt;
  private long testLong;
  private float testFloat;
  private double testDouble;
  private long expectedEnv;
  private int handleDepth;
  private CountDownLatch entered, resume;
  private RuntimeException pending;

  private Object handleCallback(Object value) {
    if (environment() != expectedEnv) {
      throw new AssertionError("Nested entry changed JNIEnv");
    }
    if (handleDepth > 0) {
      --handleDepth;
      return roundTripHandles(value);
    }
    if (entered != null) {
      entered.countDown();
      try {
        if (!resume.await(10, TimeUnit.SECONDS)) throw new AssertionError("Stack walk timed out");
      } catch (InterruptedException e) {
        throw new AssertionError(e);
      }
    } else {
      System.gc();
    }
    if (pending != null) throw pending;
    return value;
  }

  private void checkNestedHandles(Object value, String side) throws Exception {
    final int frames = 6;
    Thread carrier = Thread.currentThread();
    entered = new CountDownLatch(1);
    resume = new CountDownLatch(1);
    Throwable[] failure = new Throwable[1];
    Thread observer = new Thread(() -> {
      try {
        if (!entered.await(10, TimeUnit.SECONDS)) throw new AssertionError("Callback timed out");
        for (int pass = 0; pass < 3; ++pass) {
          System.gc();
          int natives = 0, callbacks = 0;
          for (StackTraceElement frame : carrier.getStackTrace()) {
            if (!BoundaryCost.class.getName().equals(frame.getClassName())) continue;
            if (frame.getMethodName().equals("roundTripHandles") && frame.isNativeMethod()) natives++;
            if (frame.getMethodName().equals("handleCallback")) callbacks++;
          }
          if (natives != frames || callbacks != frames) {
            throw new AssertionError("Lost nested frames " + natives + "/" + callbacks);
          }
        }
      } catch (Throwable error) {
        failure[0] = error;
      } finally {
        resume.countDown();
      }
    }, "boundary-stack-walk");
    handleDepth = frames - 1;
    observer.start();
    Object returned;
    try {
      returned = roundTripHandles(value);
    } finally {
      observer.join();
      entered = resume = null;
    }
    if (failure[0] != null) throw new AssertionError(failure[0]);
    if (returned != value || handleDepth != 0) throw new AssertionError("Nested handle changed");
    pending = new IllegalStateException("nested callback");
    handleDepth = frames - 1;
    try {
      roundTripHandles(value);
      throw new AssertionError("Nested exception disappeared");
    } catch (RuntimeException error) {
      if (error != pending) throw error;
    } finally {
      pending = null;
    }
    if (handleDepth != 0 || roundTripHandles(value) != value) {
      throw new AssertionError("Handle state did not recover after throw");
    }
    System.out.printf("BOUNDARY_NESTED,%s,frames=%d,walks=3,exception=true%n", side, frames);
  }

  private Object mixedCallback(long wide, Object value, double fp, int i) {
    if (wide != 0x123456789abcdefL || fp != -2.25 || i != -777) {
      throw new AssertionError("Varargs corrupted");
    }
    return value;
  }

  // More parameters than HotSpot can encode in its compact fingerprint.
  private static long longCallback(boolean z, byte b, char c, short s, int i, long j, float f,
      double d, Object object, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7) {
    if (!z || b != -119 || c != 0xffee || s != -31000 || i != -777
        || j != 0x123456789abcdefL || f != 0.125f || d != -2.25 || object == null
        || a0 != 0 || a1 != 1 || a2 != 2 || a3 != 3 || a4 != 4 || a5 != 5 || a6 != 6 || a7 != 7) {
      throw new AssertionError("Long JNI argument list changed");
    }
    return j;
  }

  // The original thread and its native frame are gone before final release.
  // A copy survives JNI_COMMIT and is independent of all other live copies.
  private static void transferCopies(int count, int bytes) throws Exception {
    int[] array = new int[bytes / Integer.BYTES];
    int last = array.length - 1;
    Arrays.fill(array, 0x456789ab);
    long[] copies = new long[count];
    Throwable[] failure = new Throwable[1];
    Thread producer = new Thread(() -> {
      try {
        for (int i = 0; i < count; i++) {
          copies[i] = holdInts(array, i + 1);
          if (copies[i] == 0 || array[0] != i + 1 || array[last] != ~(i + 1)) {
            throw new AssertionError("Failed JNI_COMMIT for " + bytes + " bytes");
          }
          for (int j = 0; j < i; j++) {
            if (copies[i] == copies[j]) throw new AssertionError("Live copies aliased");
          }
        }
      } catch (Throwable t) {
        failure[0] = t;
      }
    }, "array-owner");
    producer.start();
    producer.join();
    if (failure[0] != null) throw new AssertionError(failure[0]);
    System.gc();
    RuntimeException marker = new IllegalStateException("Release with exception");
    for (int i = count - 1; i >= 0; --i) {
      boolean abort = (i & 1) != 0;
      int expected = abort ? array[0] : -(i + 1);
      try {
        int value = returnInts(array, copies[i], abort, i == 0 ? marker : null);
        if (i == 0 || value != -(i + 1)) throw new AssertionError("Copy changed");
      } catch (RuntimeException t) {
        if (i != 0 || t != marker) throw t;
      }
      if (array[0] != expected || array[last] != ~expected) {
        throw new AssertionError("Wrong release mode for " + bytes + " bytes");
      }
    }
    for (int i = 1; i < last; ++i) {
      if (array[i] != 0x456789ab) {
        throw new AssertionError("Overwrote element " + i + " of " + bytes + " bytes");
      }
    }
  }

  private static final class Registered {
    private static native int echo(int value);
  }

  private static void checkServices(String side, boolean hasModule) throws Exception {
    if (hasModule && classModule() != Class.class.getMethod("getModule").invoke(BoundaryCost.class)) {
      throw new AssertionError("GetModule returned another class loader's module");
    }
    Object lock = new Object();
    synchronized (lock) {
      if (!monitorPair(lock, false) || !Thread.holdsLock(lock)) {
        throw new AssertionError("Recursive JNI monitor");
      }
    }
    try {
      monitorPair(lock, true);
      throw new AssertionError("Lost exception on monitor exit");
    } catch (IllegalArgumentException expected) {
      if (!"monitor".equals(expected.getMessage()) || Thread.holdsLock(lock)) {
        throw expected;
      }
    }
    Throwable marker = new Throwable();
    if (capture(marker) != marker) {
      throw new AssertionError("Lost exception identity");
    }
    for (int i = 0; i < 2; ++i) {
      if (registerEcho(Registered.class, true) != 0) {
        throw new AssertionError("RegisterNatives");
      }
      if (Registered.echo(i) != i + 31) {
        throw new AssertionError("Registered entry");
      }
      if (registerEcho(Registered.class, false) != 0) {
        throw new AssertionError("UnregisterNatives");
      }
      try {
        Registered.echo(i);
        throw new AssertionError("Retired entry still callable");
      } catch (UnsatisfiedLinkError expected) {
        // The library deliberately exports no name-based implementation.
      }
    }
    System.out.printf(
        "BOUNDARY_SERVICES,%s,module=%b,registrations=2,monitor=true%n", side, hasModule);
  }

  private static Object stacked(int depth, Object value, Throwable failure) {
    return stackMix(1, 2, 3, 4, 5, 6, 1f, 2, 3f, 4, 5f, 6, 7f, 8, depth, -1.25f, null,
        0x123456789abcdefL, '\uffef', 0x1.0000000000001p0, true, (byte) -5, (short) -270,
        value, failure);
  }

  private static void stackCallback(int depth) {
    if (depth == 0) {
      System.gc();
    } else {
      Object marker = new Object();
      if (stacked(depth, marker, null) != marker) {
        throw new AssertionError("Stack reference lost in nested callback");
      }
    }
  }

  private static void lockedCallback() {
    if (!Thread.holdsLock(BoundaryCost.class)) throw new AssertionError("Missing JNI monitor");
    stackCallback(1);
  }

  private static void checkStackArguments(String side) throws ReflectiveOperationException {
    Object marker = new Object();
    if (stacked(4, marker, null) != marker || stacked(0, null, null) != null) {
      throw new AssertionError("Wrong stacked reference");
    }
    RuntimeException pending = new RuntimeException();
    if (stackLocked(1, 2, 3, 4, 5, 6, marker, null) != marker
        || Thread.holdsLock(BoundaryCost.class)) {
      throw new AssertionError("Synchronized entry did not release its monitor");
    }
    try {
      stackLocked(1, 2, 3, 4, 5, 6, marker, pending);
      throw new AssertionError("Lost synchronized exception");
    } catch (RuntimeException caught) {
      if (caught != pending || Thread.holdsLock(BoundaryCost.class)) throw caught;
    }
    try {
      stacked(1, marker, pending);
      throw new AssertionError("Lost stacked exception");
    } catch (RuntimeException caught) {
      if (caught != pending) throw caught;
    }
    for (int i = 0; i < 2048; ++i) {
      long wide = 0x1234567800000000L + i;
      double exact = i == 0 ? -0.0 : -0.25 * i;
      if (stackWord(1, 2, 3, 4, 5, 6, wide) != wide
          || Double.doubleToRawLongBits(stackDouble(1, 2, 3, 4, 5, 6, 7, 8, exact))
              != Double.doubleToRawLongBits(exact)
          || stacked(0, marker, null) != marker) {
        throw new AssertionError("Wrong stacked argument at " + i);
      }
    }
    Class.forName("probe.borrowed.StackArguments").getMethod("verify").invoke(null);
    System.out.printf(
        "BOUNDARY_STACK_ARGS,%s,mixed=2048,nested=4,exception=true,max=255,locked=true%n", side);
  }

  public static void measureHandles(String image, String side) throws Exception {
    System.load(image);
    verifyThread(side);
    long env = environment();
    boolean hostEnv = Payload.matchesHostEnv(env);
    if (env == 0 || !hostEnv) {
      throw new AssertionError("GetEnv disagrees with the native entry");
    }
    BoundaryCost[] receivers = {new BoundaryCost(), new BoundaryCost()};
    int jni = version();
    String release = System.getProperty("java.specification.version");
    int expected;
    switch (release) {
      case "1.8": expected = 0x00010008; break;
      case "17": expected = 0x000a0000; break;
      case "21": expected = 0x00150000; break;
      case "25": expected = 0x00180000; break;
      default: throw new AssertionError("Unexpected Java release " + release);
    }
    if (jni != expected || !checkVersions(expected)) {
      throw new AssertionError("JNI version negotiation failed on " + side + " for Java " + release);
    }
    if (jni >= 0x00180000) {
      // Modified UTF-8 encodes U+0000 in two bytes and each surrogate in three.
      if (utfLengthAsLong("") != 0 || utfLengthAsLong("A\0\u07ff\u0800\ud83d\ude03") != 14) {
        throw new AssertionError("GetStringUTFLengthAsLong disagrees with modified UTF-8");
      }
    }
    if (jni >= 0x00130000) {
      Object builder = Thread.class.getMethod("ofVirtual").invoke(null);
      Thread unstarted = (Thread) Class.forName("java.lang.Thread$Builder")
          .getMethod("unstarted", Runnable.class).invoke(builder, (Runnable) () -> {});
      if (!virtualThread(unstarted) || virtualThread(Thread.currentThread())) {
        throw new AssertionError("IsVirtualThread dispatch failed");
      }
    }
    receivers[0].expectedEnv = env;
    int failedLine = checkMatrix();
    if (failedLine != 0) throw new AssertionError("JNI matrix failed at line " + failedLine);
    checkServices(side, jni >= 0x00090000);
    System.out.printf("BOUNDARY_JNI,%s,java=%s,version=0x%08x,virtual=%b,long_utf=%b%n",
        side, release, jni, jni >= 0x00130000, jni >= 0x00180000);
    verifyData();
    System.out.printf("BOUNDARY_MATRIX,%s,methods=90,constructors=3,fields=18,arrays=8%n", side);
    transferCopies(17, 1024);
    for (int bytes : new int[] {1028, 4096, 16384, 16388}) {
      transferCopies(17, bytes);
    }
    checkRepeatedCopies();
    checkRegionCopy(1 << 18, 1 << 18);
    checkRegionCopy(1 << 20, 1 << 20);
    checkRegionCopy(1 << 18, 1024);
    transferCopies(9, 1 << 20);
    System.out.printf("BOUNDARY_COPIES,%s,small=17,large=9,detached=true,medium=17x4%n", side);
    if (!receivers[0].verifyInvocations(receivers[1])) {
      throw new AssertionError("Reflected method or mixed JNI invocation failed");
    }
    byte[] bytes = {41};
    for (int i = 0; i < 2048; ++i) {
      Object tail = (i & 1) == 0 ? receivers[1] : null;
      if (echoTail(receivers[0], 0x123456789abcdefL, null, -7, bytes, tail) != tail
          || receivers[0].registerMix(-5, 1.5f, -2.25, receivers[1], 3.125f,
              0x123456789abcdefL, -4.5, 5.25f, -6.75, -9, 7.125f, -8.875, null,
              receivers[1]) != 0x1.0000000000001p0) {
        throw new AssertionError("Register arguments or return value changed at " + i);
      }
    }
    System.out.printf("BOUNDARY_ARGUMENTS,%s,registers=2048,overflow=true%n", side);
    checkStackArguments(side);
    if (!initializeCalls() || staticCall(7) != 0x100000007L
        || receivers[0].varargCall(13) != 14
        || receivers[0].nonvirtualCall(BoundaryCost.class, receivers[1]) != receivers[1]
        || receivers[0].nonvirtualCall(BoundaryCost.class, null) != null) {
      throw new AssertionError("JNI callback result changed");
    }
    if (receivers[0].roundTripHandles(receivers[1]) != receivers[1]) {
      throw new AssertionError("Handle identity lost across nested JNI and GC");
    }
    receivers[0].checkNestedHandles(receivers[1], side);
    for (int size : new int[] {1, 128, 4096, 1048576}) {
      byte[] source = new byte[size], destination = new byte[size];
      Arrays.fill(source, (byte) -71);
      if (!receivers[0].verifyCritical(source, destination)
          || destination[0] != -71 || destination[size - 1] != -71) {
        throw new AssertionError("Nested primitive array access failed at size " + size);
      }
    }
    System.out.printf("BOUNDARY_CRITICAL,%s,pairs=4%n", side);
    for (boolean copy : new boolean[] {false, true}) {
      int reused = 0;
      long last = 0;
      int pairs = 100000;
      for (int i = 0; i <= pairs; i++) {
        long bits = receivers[i & 1].handleBits(copy);
        if (bits == 0) {
          throw new AssertionError("Missing local handle");
        }
        if (bits == last) {
          reused++;
        }
        last = bits;
      }
      System.out.printf("BOUNDARY_HANDLES,%s,%s,host_env=%b,pairs=%d,reused=%d%n",
          side, copy ? "new_local" : "receiver", hostEnv, pairs, reused);
    }
    if (!receivers[0].initialize()) throw new AssertionError("Missing callback");
    receivers[0].fieldValue = 73;
    boolean bionic = "bionic".equals(side);
    int watch = Payload.watchDispatch(receivers[0]);
    if (watch == 0) {
      try {
        if (receivers[0].readField() != 73 || staticCall(7) != 0x100000007L
            || staticCallV(9) != 0x100000009L || intElements(new int[] {71}) != 71
            || !monitorPair(receivers[0], false)) {
          throw new AssertionError("JVMTI callback result");
        }
      } finally {
        if (Payload.watchDispatch(null) != 1) {
          throw new AssertionError("JVMTI callback count");
        }
      }
    } else if (watch != -1) {
      throw new AssertionError("JVMTI installation failed");
    }
    if (receivers[0].readField() != 73 || staticCall(7) != 0x100000007L
        || staticCallV(9) != 0x100000009L || intElements(new int[] {71}) != 71
        || !monitorPair(receivers[0], false)) {
      throw new AssertionError("JNI dispatch after restore");
    }
    boolean peer = bionic || (Payload.guestCapabilities() & Payload.PEER_ROUTER) != 0;
    if (!peer) throw new AssertionError("Missing VM peer router");
    receivers[0].expectPeer = true;
    receivers[0].expectedGroup = new ThreadGroup("gw-peer-group");
    checkWorker(receivers[0], side, true);
    System.out.printf("BOUNDARY_PEER,%s,host_env=%b,group=%b,cycles=2%n",
        side, peer, receivers[0].expectedGroup != null);
    if (environment() != env) {
      throw new AssertionError("JNIEnv changed on the same carrier");
    }
  }

  public static void measureBindings(String image, String side) throws Exception {
    System.load(image);
    verifyThread(side);
    sample(side, "int", i -> scalar(i), i -> i + 1, false, true);
    // The generated class exists only in this probe. Resolve it before timing.
    IntBinaryOperator target = Class.forName("probe.borrowed.BindingTargets")
        .asSubclass(IntBinaryOperator.class).getDeclaredConstructor().newInstance();
    Class<?> owner = target.getClass();
    int count = registerTargets(null, false);
    if (count != 2112) throw new AssertionError("Unexpected target count " + count);
    long[] before = new long[3], after = new long[3];
    for (int pass = 0; pass < 2; ++pass) {
      long low = Payload.bionicAllocated();
      Payload.boundaryUsage(before);
      long wall = System.nanoTime();
      if (registerTargets(owner, true) != 0) throw new AssertionError("RegisterNatives");
      wall = System.nanoTime() - wall;
      Payload.boundaryUsage(after);
      long high = Payload.bionicAllocated();
      for (int i = 0; i < count; ++i) {
        if (target.applyAsInt(i, i) != 2 * i + 17) {
          throw new AssertionError("Wrong native target " + i);
        }
      }
      if (pass == 0) {
        for (int width : new int[] {1, 16, 64, 256, 1024, 1984}) {
          // Coprime stride visits every target in each working set.
          sample(side, "bank_" + width, i -> target.applyAsInt((i * 733) % width, i),
              i -> i + 17 + (i * 733) % width, false, true);
        }
        sample(side, "overflow", i -> target.applyAsInt(2048 + (i & 63), i),
            i -> i + 17 + 2048 + (i & 63), false, true);
      }
      if (registerTargets(owner, false) != 0) throw new AssertionError("UnregisterNatives");
      try {
        target.applyAsInt(0, 2);
        throw new AssertionError("Method still bound after unregister");
      } catch (UnsatisfiedLinkError expected) {
        // The second pass must be able to register the same class again.
      }
      System.out.printf("BANK,%s,%d,%d,%d,%d,%d,%d,%d%n", side, pass, count, low, high,
          Payload.bionicAllocated(), wall, after[0] - before[0]);
    }
  }

  public static void measureSignatures(String image, String side) {
    System.load(image);
    verifyThread(side);
    BoundaryCost fixture = new BoundaryCost();
    if (!initializeCalls()) throw new AssertionError("Callback initialization failed");
    Object value = new Object();
    byte[] bytes = {41};
    sample(side, "double", i -> (long) fraction(i), i -> i + 1, false, true);
    sample(side, "mixed", i -> mixed(i, 12L, 2f, 3.0, 1L, value), i -> i + 18, false, true);
    sample(side, "full_registers", i -> Double.doubleToRawLongBits(fixture.registerMix(
        -5, 1.5f, -2.25, value, 3.125f, 0x123456789abcdefL, -4.5, 5.25f, -6.75, -9, 7.125f,
        -8.875, null, value)), i -> 0x3ff0000000000001L, false, true);
    sample(side, "echo_tail", i -> echoTail(fixture, 0x123456789abcdefL, null, -7, bytes, value)
        == value ? 1 : 0, i -> 1, false, true);
    sample(side, "stack_word", i -> stackWord(1, 2, 3, 4, 5, 6, 0x100000000L + i),
        i -> 0x100000000L + i, false, true);
    sample(side, "stack_double", i -> (long) stackDouble(1, 2, 3, 4, 5, 6, 7, 8, i),
        i -> i, false, true);
    sample(side, "stack_mixed", i -> stacked(0, value, null) == value ? 1 : 0,
        i -> 1, false, true);
    sample(side, "static_a", i -> staticCall(i), i -> 0x100000000L + i, false, true);
    sample(side, "static_v", i -> staticCallV(i), i -> 0x100000000L + i, false, true);
    sample(side, "varargs", i -> fixture.varargCall(i), i -> i + 1, false, true);
    sample(side, "nonvirtual_a", i -> fixture.nonvirtualCall(BoundaryCost.class, value)
        == value ? 1 : 0, i -> 1, false, true);
  }

  private static void verifyData() {
    if (!initializeData()) throw new AssertionError("Static field lookup failed");
    int[] ints = {-7, 31};
    Object[] refs = {ints, null};
    String text = "A\0中";
    writeStatic(-43);
    writeRegion(ints, 29);
    writeObject(refs, text);
    if (staticNumber != -43 || readStatic() != -43 || readRegion(ints) != -7 || ints[1] != 29
        || intElements(ints) != -7 || readObject(refs) != ints || refs[1] != text
        || textLength(text) != 3 || textBytes(text) != 6 || textRegion(text) != '中') {
      throw new AssertionError("JNI data round trip");
    }
    writeObject(refs, null);
    if (refs[1] != null) throw new AssertionError("JNI null array value");
    if (textChars(text) != '中' || textCritical(text) != '中' || !textUtf(text)
        || !text.equals(makeText()) || stringClass() != String.class
        || !isString(text, String.class) || isString(ints, String.class)
        || referenceKind(text, false) != 2 || referenceKind(text, true) != 3
        || !Arrays.equals(makeBytes(32), new byte[32])) {
      throw new AssertionError("JNI string, class or reference round trip");
    }
    try {
      writeRegion(new int[1], 42);
      throw new AssertionError("Array bounds exception missing");
    } catch (ArrayIndexOutOfBoundsException expected) {
      if (readRegion(ints) != -7) throw new AssertionError("Recovery after array exception");
    }
  }

  public static void measureData(String image, String side) {
    System.load(image);
    verifyThread(side);
    verifyData();
    int[] ints = {37, 0};
    Object[] refs = {ints, null};
    String text = "A\0中";
    sample(side, "int", i -> scalar(i), i -> i + 1, false, true);
    sample(side, "get_static", i -> readStatic(), i -> -43, false, true);
    sample(side, "set_static", i -> {
      writeStatic(i);
      return staticNumber;
    }, i -> i, false, true);
    sample(side, "get_region", i -> readRegion(ints), i -> 37, false, true);
    sample(side, "set_region", i -> {
      writeRegion(ints, i);
      return ints[1];
    }, i -> i, false, true);
    sample(side, "int_elements", i -> intElements(ints), i -> 37, false, true);
    sample(side, "object_get", i -> readObject(refs) == ints ? 1 : 0, i -> 1, false, true);
    sample(side, "object_set", i -> {
      Object value = (i & 1) == 0 ? null : ints;
      writeObject(refs, value);
      return refs[1] == value ? 1 : 0;
    }, i -> 1, false, true);
    sample(side, "string_length", i -> textLength(text), i -> 3, false, true);
    sample(side, "string_bytes", i -> textBytes(text), i -> 6, false, true);
    sample(side, "string_region", i -> textRegion(text), i -> '中', false, true);
    sample(side, "string_chars", i -> textChars(text), i -> '中', false, true);
    sample(side, "string_critical", i -> textCritical(text), i -> '中', false, true);
    sample(side, "string_utf", i -> textUtf(text) ? 1 : 0, i -> 1, false, true);
    sample(side, "new_string", i -> text.equals(makeText()) ? 1 : 0, i -> 1, false, true);
    sample(side, "global_ref", i -> referenceKind(text, false), i -> 2, false, true);
    sample(side, "weak_ref", i -> referenceKind(text, true), i -> 3, false, true);
    sample(side, "find_class", i -> stringClass() == String.class ? 1 : 0, i -> 1, false, true);
    sample(side, "instance_of", i -> isString(text, String.class) ? 1 : 0, i -> 1, false, true);
    sample(side, "new_bytes", i -> makeBytes(i & 31).length, i -> i & 31, false, true);
    Object lock = new Object();
    Throwable marker = new Throwable();
    sample(side, "monitor", i -> monitorPair(lock, false) ? 1 : 0, i -> 1, false, true);
    sample(side, "throw_catch", i -> capture(marker) == marker ? 1 : 0, i -> 1, false, true);
  }

  private static void measureIntRegions(String side, int bytes) {
    // Separate read and write costs. A round trip can hide a slow direction.
    ByteBuffer buf = ByteBuffer.allocateDirect(bytes + 16).order(java.nio.ByteOrder.nativeOrder());
    long base = address(buf);
    if (base == 0) throw new AssertionError("Missing direct buffer address");
    int n = bytes / Integer.BYTES;
    int[] array = new int[n + 2];
    for (int order = 0; order < 4; ++order) {
      int start = order / 2;
      int offset = (int) (-base & 7) + (order % 2) * Integer.BYTES;
      long addr = base + offset;
      int last = start + n - 1;
      int limit = (64 << 20) / bytes;
      String key = start + "_" + (order % 2) + "_" + bytes;
      for (int j = 0; j < n; ++j) array[start + j] = 37 + j * 1000003;
      sample(side, "get_region_" + key, i -> {
        array[last] = i;
        return getInts(array, start, n, buf, addr);
      }, i -> i + 37, false, true, limit);
      for (int j = 0; j < n; ++j) {
        if (array[start + j] != buf.getInt(offset + j * 4)) throw new AssertionError("Get " + key);
      }
      Arrays.fill(array, 0);
      sample(side, "set_region_" + key, i -> {
        setInts(array, start, n, buf, addr, i);
        return array[start] + array[last];
      }, i -> i + 37, false, true, limit);
      for (int j = 0; j < n; ++j) {
        if (array[start + j] != buf.getInt(offset + j * 4)) throw new AssertionError("Set " + key);
      }
      if ((start > 0 && array[0] != 0) || array[last + 1] != 0) {
        throw new AssertionError("Overwrote region boundary " + key);
      }
    }
  }

  private static void editBatch(int[] array, int seed, int count) {
    int last = array.length - 1;
    for (int i = 0; i < count; ++i) {
      int value = seed + i;
      if (!editInts(array, last, value) || array[0] != seed || array[last] != value) {
        throw new AssertionError("Wrong array contents on carrier " + seed);
      }
    }
  }

  private static void rendezvous(Phaser group) throws Exception {
    if (group.awaitAdvanceInterruptibly(group.arrive(), 20, TimeUnit.SECONDS) < 0) {
      throw new AssertionError("Concurrent array measurement stopped");
    }
  }

  private static void measureArrayThreads(String side, int workers) throws Exception {
    // Keep carriers and source arrays alive across all trials. Exclude thread
    // startup, first attachment and teardown from both timing intervals.
    int count = workers == 1 ? 140000 : workers <= 8 ? 65000 : 30000;
    Thread[] threads = new Thread[workers];
    Phaser group = new Phaser(workers + 1);
    AtomicReference<Throwable> failure = new AtomicReference<>();
    long[][] cpu = new long[5][workers];
    try {
      for (int i = 0; i < workers; ++i) {
        final int slot = i;
        threads[i] = new Thread(() -> {
          try {
            if (threadId() != Payload.hostTid()) throw new AssertionError("Changed carrier");
            long[] before = new long[3], after = new long[3];
            int[] array = new int[32];
            int seed = (slot + 1) * 1000003;
            array[0] = seed;
            editBatch(array, seed, 15000);
            rendezvous(group);
            for (long[] trial : cpu) {
              rendezvous(group);
              Payload.boundaryUsage(before);
              editBatch(array, seed, count);
              Payload.boundaryUsage(after);
              trial[slot] = after[0] - before[0];
              rendezvous(group);
            }
          } catch (Throwable error) {
            failure.compareAndSet(null, error);
            group.forceTermination();
          }
        }, "array-carrier-" + slot);
        threads[i].start();
      }
      rendezvous(group);
      for (int trial = 0; trial < cpu.length; ++trial) {
        long start = System.nanoTime();
        rendezvous(group);
        rendezvous(group);
        long wall = System.nanoTime() - start;
        System.out.println("BOUNDARY_ARRAY_THREADS," + side + "," + workers + "," + trial
            + "," + (workers * count) + "," + wall + "," + Arrays.stream(cpu[trial]).sum());
      }
    } catch (Throwable error) {
      failure.compareAndSet(null, error);
      // On success the last workers can still be returning from awaitAdvance.
      // Terminating that phase would make a completed trial look cancelled.
      group.forceTermination();
    } finally {
      for (Thread t : threads) if (t != null) t.join();
    }
    if (failure.get() != null) throw new AssertionError("Concurrent array access", failure.get());
  }

  private static void checkRepeatedCopies() {
    int[] a = new int[1 << 18];
    int mid = a.length / 2;
    a[mid] = 37;
    long first = holdInts(a, 1);
    if (first == 0) throw new AssertionError("Missing first copy");
    try {
      if (a[0] != 1) throw new AssertionError("Initial commit");
      a[mid] = 73;
      long second = holdInts(a, 2);
      if (second == 0) throw new AssertionError("Missing second copy");
      try {
        if (a[0] != 2 || a[mid] != 73) throw new AssertionError("Stale second copy");
        recommitInts(a, first);
        if (a[0] != -1 || a[mid] != 37) throw new AssertionError("Shared copies");
        a[mid] = 99;
        // Even an unchanged native copy must overwrite the intervening Java write.
        recommitInts(a, first);
        if (a[mid] != 37) throw new AssertionError("Skipped repeated commit");
      } finally {
        returnInts(a, second, false, null);
      }
      if (a[0] != -2 || a[mid] != 73) throw new AssertionError("Lost second snapshot");
      a[mid] = 101;
    } finally {
      returnInts(a, first, true, null);
    }
    if (a[0] != -2 || a[mid] != 101) throw new AssertionError("Abort overwrote array");
  }

  private static void checkRegionCopy(int length, int count) {
    int[] array = new int[length];
    int start = (length - count) / 2;
    int bytes = count * Integer.BYTES;
    ByteBuffer buf = ByteBuffer.allocateDirect(bytes + 8).order(java.nio.ByteOrder.nativeOrder());
    long base = address(buf);
    if (base == 0) throw new AssertionError("Missing direct buffer address");
    buf.putInt(0, -7).putInt(bytes + 4, -9);
    for (int i = 0; i < count; ++i) array[start + i] = 37 + i;
    getInts(array, start, count, buf, base + 4);
    if (buf.getInt(0) != -7 || buf.getInt(bytes + 4) != -9) {
      throw new AssertionError("Read exceeded direct buffer range");
    }
    for (int i = 0; i < count; ++i) {
      if (buf.getInt(4 + i * Integer.BYTES) != 37 + i) throw new AssertionError("Read at " + i);
    }
    Arrays.fill(array, -1);
    setInts(array, start, count, buf, base + 4, 36 + count);
    for (int i = 0; i < length; ++i) {
      int expected = i < start || i >= start + count ? -1 : 37 + i - start;
      if (array[i] != expected) throw new AssertionError("Write at " + i);
    }
  }

  public static void measureElements(String image, String side) throws Exception {
    System.load(image);
    verifyThread(side);
    sample(side, "int", i -> scalar(i), i -> i + 1, false, true);
    for (int bytes : new int[] {128, 1024, 1025, 4096, 1 << 20, 4 << 20}) {
      byte[] array = new byte[bytes];
      Arrays.fill(array, (byte) 37);
      sample(side, "byte_abort_" + bytes, i -> elements(array), i -> 74, false, true,
          (128 << 20) / bytes);
    }
    for (int bytes : new int[] {8, 1024, 1028, 1 << 20}) {
      int[] array = new int[bytes / Integer.BYTES];
      int last = array.length - 1;
      array[0] = 37;
      int limit = (128 << 20) / bytes;
      sample(side, "int_abort_" + bytes, i -> intElements(array), i -> 37, false, true, limit);
      sample(side, "int_write_" + bytes, i -> {
        if (!editInts(array, last, i) || array[0] != 37) throw new AssertionError("Array write");
        return array[last];
      }, i -> i, false, true, limit);
    }
    measureIntRegions(side, 1024);
    measureIntRegions(side, 65536);
    for (int workers : new int[] {1, 4, 8, 20}) measureArrayThreads(side, workers);
  }

  public static void measureStages(String image, String side) {
    System.load(image);
    verifyThread(side);
    BoundaryCost fixture = new BoundaryCost();
    if (!fixture.initialize()) {
      throw new AssertionError("Field initialization failed");
    }

    sample(side, "int", i -> scalar(i), i -> i + 1, false, true);
    sample(side, "local_frame", i -> localFrame(i), i -> i + 1, false, true);
    fixture.fieldValue = 73;
    sample(side, "get_long_field", i -> fixture.readField(), i -> 73, false, true);
    sample(side, "set_long_field", i -> {
      fixture.writeField(i + 1000L);
      return fixture.fieldValue;
    }, i -> i + 1000L, false, true);
    byte[] source = {37};
    byte[] destination = {0};
    sample(side, "critical_pair", i -> {
      destination[0] = 0;
      return fixture.criticalPair(source, destination, false) + destination[0];
    }, i -> 74, false, true);
    sample(side, "stream_positions", i -> {
      fixture.fieldValue = i;
      fixture.outputPosition = 2L * i;
      destination[0] = 0;
      int result = fixture.criticalPair(source, destination, true);
      if (fixture.fieldValue != i + 1 || fixture.outputPosition != 2L * i + 1) {
        throw new AssertionError("Stream positions did not advance");
      }
      return result + destination[0];
    }, i -> 74, false, true);
    sample(side, "reentry4", i -> fixture.reenter(4), i -> 5, false, true);
  }

  public static void measure(String image, String side) throws Exception {
    System.load(image);
    long start = System.nanoTime();
    if (scalar(3) != 4) {
      throw new AssertionError("Cold entry failed");
    }
    System.out.printf("BOUNDARY_COLD,%s,%d%n", side, System.nanoTime() - start);
    verifyThread(side);

    BoundaryCost fixture = new BoundaryCost();
    if (!fixture.initialize()) {
      throw new AssertionError("Callback initialization failed");
    }
    Object token = new Object();
    byte[] array = new byte[4096];
    Arrays.fill(array, (byte) 37);
    ByteBuffer direct = ByteBuffer.allocateDirect(64);
    long pointer = address(direct);
    if (pointer == 0) {
      throw new AssertionError("Expected a direct buffer address");
    }

    sample(side, "int", i -> scalar(i), i -> i + 1, true);
    sample(side, "double", i -> (long) fraction(i), i -> i + 1, true);
    sample(side, "mixed", i -> mixed(i, 12L, 2.0f, 3.0, pointer, token), i -> i + 18, true);
    sample(side, "reference", i -> reference(token) ? 1 : 0, i -> 1, true);
    sample(side, "array0", i -> array(array, 0), i -> 0, true);
    sample(side, "array64", i -> array(array, 64), i -> 74, true);
    sample(side, "array4096", i -> array(array, 4096), i -> 74, true);
    sample(side, "direct", i -> address(direct), i -> pointer, true);
    sample(side, "tls", i -> tls(i), i -> i + 1, true);
    int jniVersion = version();
    if (jniVersion < 0x00010006) {
      throw new AssertionError("Unexpected JNI version " + jniVersion);
    }
    sample(side, "reverse", i -> version(), i -> jniVersion, true);
    sample(side, "callback", i -> fixture.reenter(1), i -> 2, false);
    sample(side, "reentry4", i -> fixture.reenter(4), i -> 5, false);
    sample(side, "reentry12", i -> fixture.reenter(12), i -> 13, false);
    checkWorker(fixture, side, false);
  }

  private static void checkWorker(BoundaryCost fixture, String side, boolean verify)
      throws InterruptedException {
    if (!fixture.startWorker(verify, fixture.expectedGroup)) {
      throw new AssertionError("Could not start native callback thread");
    }
    long deadline = System.nanoTime() + 15000000000L;
    while (!fixture.workerDone && System.nanoTime() < deadline) {
      Thread.sleep(1);
    }
    if (!fixture.workerDone) {
      throw new AssertionError("Native callback thread timed out");
    }
    long[] worker = fixture.finishWorker();
    if (worker == null || worker[2] != 500500 || !fixture.workerDone) {
      throw new AssertionError("Native callback thread did not complete");
    }
    System.out.printf(
        "BOUNDARY_GNU_THREAD,%s,1000,%d,%d,%d%n", side, worker[0], worker[1], worker[2]);
  }
}
