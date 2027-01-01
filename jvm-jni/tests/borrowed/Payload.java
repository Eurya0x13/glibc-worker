package probe.borrowed;

import java.lang.ref.WeakReference;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.file.Paths;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

public final class Payload {
  private static native long hostTp();
  public static native int hostTid();
  public static native int guestCapabilities();
  public static final int PEER_ROUTER = 1, PROCESS_INIT = 2;
  public static native int watchDispatch(Object receiver);
  public static native boolean matchesHostEnv(long candidate);
  private static native int reportDescriptor();
  private static native int unloaded();
  static native boolean mappedImage(String name);
  static native long lastGuestHandle();
  private static native boolean lookupLoaded(long handle);
  static native long bufferAddress(java.nio.ByteBuffer buffer);
  static native boolean pointerAuditEnabled();
  static native long pointerAuditAlloc(int capacity);
  static native java.nio.ByteBuffer pointerAuditBuffer(long handle);
  static native void pointerAuditCheck(
      long handle, java.nio.ByteBuffer buffer, int offset, int length, boolean before);
  static native void pointerAuditFree(long handle, java.nio.ByteBuffer buffer);
  static native boolean retiredGuestHandle(long handle);
  static native int snappySignal(boolean start);
  static native boolean snappyMatches(
      java.nio.ByteBuffer expected, java.nio.ByteBuffer actual, int length);
  public static native void boundaryUsage(long[] result);
  public static native long bionicAllocated();
  public static native boolean boundaryMetrics(String side, String operation, boolean begin);
  private static native int retireCarrier();
  private static native int checkReattach(Class<?> methods);
  private static final int EBUSY = 16;
  private static int initialized;
  private static final ThreadLocal<ConcurrentUnload> suspended = new ThreadLocal<>();

  private static final class ConcurrentUnload {
    final CountDownLatch entered = new CountDownLatch(1);
    final CountDownLatch resume = new CountDownLatch(1);
    final CountDownLatch idle = new CountDownLatch(1);
    final CountDownLatch retire = new CountDownLatch(1);
    final AtomicReference<Throwable> failure = new AtomicReference<>();
    long originalHandle;
    Method registered;
  }

  private Payload() {}

  public static int onLoad() {
    initialized++;
    ConcurrentUnload test = suspended.get();
    if (test != null) {
      verifyLookupDuringLoad(test.originalHandle);
    }
    return reportDescriptor();
  }

  private static void verifyLookupDuringLoad(long handle) {
    CountDownLatch done = new CountDownLatch(1);
    AtomicReference<Throwable> failure = new AtomicReference<>();
    Thread probe = new Thread(() -> {
      try {
        if (handle == 0 || !lookupLoaded(handle)) {
          throw new AssertionError("Owner lookup failed during JNI_OnLoad");
        }
      } catch (Throwable e) {
        failure.set(e);
      } finally {
        done.countDown();
      }
    }, "sdk-test-owner-lookup");
    probe.setDaemon(true);
    probe.start();
    await(done);
    if (failure.get() != null) {
      throw new AssertionError("Lookup must work without carrier admission", failure.get());
    }
  }

  private static boolean mapped() {
    return mappedImage("libborrowed_probe.so");
  }

  public static long callback(long expectedTp, int expectedTid, long result) {
    if (hostTp() != expectedTp || hostTid() != expectedTid) {
      throw new AssertionError("JNI callback changed carrier");
    }

    ConcurrentUnload test = suspended.get();
    // Keep this native call and its Guest stack live while a second caller
    // enters Guest and while the VM tries to unload a different library.
    if (test != null && result == 1042) {
      test.entered.countDown();
      await(test.resume);
    }
    return result;
  }

  private static void await(CountDownLatch latch) {
    try {
      if (!latch.await(15, TimeUnit.SECONDS)) {
        throw new AssertionError("Timed out waiting for concurrent JNI test");
      }
    } catch (InterruptedException e) {
      Thread.currentThread().interrupt();
      throw new AssertionError(e);
    }
  }

  static void retireWhenIdle() throws InterruptedException {
    long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(15);
    int error;
    do {
      error = retireCarrier();
      if (error == 0) {
        return;
      }
      if (error != EBUSY) {
        break;
      }
      Thread.sleep(20);
    } while (System.nanoTime() < deadline);
    throw new AssertionError("Cannot retire JNI carrier, errno=" + error);
  }

  private static Class<?> exercise(URLClassLoader loader, String image, boolean absolute)
      throws Exception {
    Class<?> methods = Class.forName("probe.borrowed.NativeMethods", true, loader);
    long reply =
        (Long) methods.getMethod("exercise", String.class, boolean.class, long.class, int.class)
            .invoke(null, image, absolute, hostTp(), hostTid());
    if (reply != 1042) {
      throw new AssertionError("Guest dispatch result " + reply);
    }
    return methods;
  }

  private static WeakReference<ClassLoader> invoke(
      URL jar, String image, boolean absolute, boolean mixed)
      throws Exception {
    try (URLClassLoader loader =
             new URLClassLoader(new URL[] {jar}, Payload.class.getClassLoader())) {
      Class<?> methods = exercise(loader, image, absolute);
      if (mixed) {
        long handle = lastGuestHandle();
        methods.getMethod("checkPlatform", int.class).invoke(null, hostTid());
        if (handle == 0 || handle != lastGuestHandle() || !mappedImage("libborrowed_platform.so")) {
          throw new AssertionError("Platform load changed Guest ownership");
        }
      }
      if (absolute && initialized == 1 && checkReattach(methods) != 0) {
        throw new AssertionError("Guest state survived native thread detach");
      }
      if (!mapped()) {
        throw new AssertionError("Guest image was not mapped");
      }
      return new WeakReference<>(loader);
    }
  }

  private static void waitForUnload(WeakReference<ClassLoader> weak, int cycle) throws Exception {
    long deadline = System.nanoTime() + 15_000_000_000L;
    while (weak.get() != null || unloaded() != cycle || mapped()
        || mappedImage("libborrowed_platform.so")) {
      if (System.nanoTime() >= deadline) {
        throw new AssertionError("Library did not unload in cycle " + cycle + " collected="
            + (weak.get() == null) + " unloads=" + unloaded() + " mapped=" + mapped());
      }
      System.gc();
      Thread.sleep(20);
    }
  }

  private static void verifyCycle(URL jar, String image, int cycle, boolean mixed) throws Exception {
    WeakReference<ClassLoader> weak = invoke(jar, image, cycle == 1, mixed);
    long handle = lastGuestHandle();
    if (initialized != cycle) {
      throw new AssertionError("JNI_OnLoad count " + initialized);
    }
    waitForUnload(weak, cycle);
    if (mixed) {
      if (!retiredGuestHandle(handle)) {
        throw new AssertionError("Collected ClassLoader retained its Guest module");
      }
      System.out.println("BAMBOO_MIXED_LOADER cycle=" + cycle + " retired=1");
    }
    retireWhenIdle();
  }

  private static Thread startHeldCarrier(URL jar, String image, ConcurrentUnload test) {
    Thread thread = new Thread(() -> {
      try (URLClassLoader loader =
               new URLClassLoader(new URL[] {jar}, Payload.class.getClassLoader())) {
        suspended.set(test);
        test.registered =
            loader.loadClass("probe.borrowed.NativeMethods").getMethod("checkRegistered");
        exercise(loader, image, true);
        test.idle.countDown();
        await(test.retire);
        test.registered = null;
        retireWhenIdle();
      } catch (Throwable e) {
        test.failure.set(e);
        test.entered.countDown();
        test.idle.countDown();
      } finally {
        suspended.remove();
      }
    }, "sdk-test-held-carrier");
    thread.start();
    return thread;
  }

  private static void checkAdditionalCarrier(Method registered) throws Exception {
    AtomicReference<Throwable> failure = new AtomicReference<>();
    Thread thread = new Thread(() -> {
      try {
        int value = (Integer) registered.invoke(null);
        if (value != 4) {
          throw new AssertionError("Unexpected concurrent carrier result " + value);
        }
        retireWhenIdle();
      } catch (InvocationTargetException e) {
        failure.set(e.getCause());
      } catch (Throwable e) {
        failure.set(e);
      }
    }, "sdk-test-additional-carrier");
    thread.start();
    thread.join();
    if (failure.get() != null) {
      throw new AssertionError("Concurrent carrier check failed", failure.get());
    }
  }

  private static void waitForQueuedUnload(URL jar, String image, WeakReference<ClassLoader> weak)
      throws Exception {
    long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(12);
    while (System.nanoTime() < deadline) {
      System.gc();
      if (weak.get() == null) {
        try {
          invoke(jar, image, true, false);
          throw new AssertionError("Reloaded before the held callback returned");
        } catch (InvocationTargetException e) {
          Throwable cause = e.getCause();
          if (cause instanceof UnsatisfiedLinkError
              && cause.getMessage().contains("still unloading")) {
            return;
          }
        }
      }
      Thread.sleep(20);
    }
    throw new AssertionError("Cleaner did not hand off Guest unload");
  }

  private static void verifyConcurrentUnload(URL jar, String original) throws Exception {
    String held = Paths.get(original).resolveSibling("libborrowed_hold.so").toString();
    ConcurrentUnload test = new ConcurrentUnload();
    URLClassLoader loader = new URLClassLoader(new URL[] {jar}, Payload.class.getClassLoader());
    Thread holder = null;
    try {
      exercise(loader, original, true);
      test.originalHandle = lastGuestHandle();
      holder = startHeldCarrier(jar, held, test);
      await(test.entered);
      if (test.failure.get() != null) {
        throw new AssertionError("Cannot enter held JNI callback", test.failure.get());
      }
      checkAdditionalCarrier(test.registered);
      WeakReference<ClassLoader> weak = new WeakReference<>(loader);
      loader.close();
      loader = null;

      waitForQueuedUnload(jar, original, weak);
      if (unloaded() != 2 || !mapped()) {
        throw new AssertionError("Pending unload ran during the held JNI callback");
      }

      test.resume.countDown();
      await(test.idle);
      if (test.failure.get() != null) {
        throw new AssertionError("Held JNI callback failed", test.failure.get());
      }
      waitForUnload(weak, 3);
      checkAdditionalCarrier(test.registered);

      // Retire and re-admit this thread when reloading the original image.
      retireWhenIdle();
      WeakReference<ClassLoader> reload = invoke(jar, original, true, false);
      waitForUnload(reload, 4);
    } finally {
      if (loader != null) {
        loader.close();
      }
      test.resume.countDown();
      test.retire.countDown();
      if (holder != null) {
        holder.join();
      }
    }
    if (test.failure.get() != null) {
      throw new AssertionError("Held JNI carrier failed", test.failure.get());
    }
    waitForUnload(new WeakReference<>(null), 5);
  }

  /* A focused run avoids unrelated lifecycle fixtures when testing a
     diagnostic Zstd binary against a previously built SDK snapshot. */
  public static void runZstdAudit(String jar, String image) throws Throwable {
    Throwable[] failure = {null};
    Thread carrier = new Thread(() -> {
      try {
        Codecs.run(Paths.get(jar).getParent(), Paths.get(image).getParent());
        retireWhenIdle();
      } catch (Throwable error) {
        failure[0] = error;
      }
    }, "sdk-zstd-audit-carrier");
    carrier.start();
    carrier.join();
    if (failure[0] != null) {
      throw failure[0];
    }
  }

  private static WeakReference<ClassLoader> measureBoundary(
      URL jar, String image, String side, String method) throws Exception {
    try (URLClassLoader loader =
             new URLClassLoader(new URL[] {jar}, Payload.class.getClassLoader())) {
      Class<?> cost = loader.loadClass("probe.borrowed.BoundaryCost");
      cost.getMethod(method, String.class, String.class).invoke(null, image, side);
      return new WeakReference<>(loader);
    }
  }

  public static void runBoundaryCost(String jar, String image) throws Throwable {
    runBoundaryOnCarrier(jar, image, "measure");
  }

  public static void runBoundaryParallel(String jar, String image) throws Throwable {
    runBoundaryOnCarrier(jar, image, "measureParallel");
  }

  public static void runBoundarySwitch(String jar, String image) throws Throwable {
    runBoundaryOnCarrier(jar, image, "measureSwitch");
  }

  public static void runBoundaryStages(String jar, String image) throws Throwable {
    runBoundaryOnCarrier(jar, image, "measureStages");
  }

  public static void runBoundaryBindings(String jar, String image) throws Throwable {
    runBoundaryOnCarrier(jar, image, "measureBindings");
  }

  public static void runBoundaryData(String jar, String image) throws Throwable {
    runBoundaryOnCarrier(jar, image, "measureData");
  }

  public static void runBoundaryElements(String jar, String image) throws Throwable {
    runBoundaryOnCarrier(jar, image, "measureElements");
  }

  public static void runBoundarySignatures(String jar, String image) throws Throwable {
    runBoundaryOnCarrier(jar, image, "measureSignatures");
  }

  public static void runBoundaryZstd(String jar, String image) throws Throwable {
    onBenchmarkThread(() -> Codecs.measureZstd(Paths.get(jar).getParent()));
  }

  public static void runBoundaryHandles(String jar, String image) throws Throwable {
    if ((guestCapabilities() & PROCESS_INIT) != 0) {
      // First use after Guest startup used to change SIGCHLD on JDK 21.
      System.getenv("GW_DOMAIN_JAR");
      Class.forName("1.8".equals(System.getProperty("java.specification.version"))
          ? "java.lang.UNIXProcess" : "java.lang.ProcessImpl");
      System.out.println("BAMBOO_PROCESS_INIT after_start=1");
    }
    runBoundaryOnCarrier(jar, image, "measureHandles");
  }

  private static void runBoundaryOnCarrier(String jar, String image, String method)
      throws Throwable {
    onBenchmarkThread(() -> runBoundary(jar, image, method));
  }

  private interface Benchmark {
    void run() throws Exception;
  }

  private static void onBenchmarkThread(Benchmark benchmark) throws Throwable {
    Throwable[] failure = {null};
    Thread carrier = new Thread(() -> {
      try {
        benchmark.run();
      } catch (Throwable error) {
        failure[0] = error;
      }
    }, "boundary-benchmark");
    carrier.start();
    carrier.join();
    if (failure[0] != null) {
      throw failure[0];
    }
  }

  private static void runBoundary(String jar, String image, String method) throws Exception {
    URL url = Paths.get(jar).toUri().toURL();
    String nativeDir = Paths.get(image).getParent().toString();
    measureBoundary(url, nativeDir + "/libboundary_bionic.so", "bionic", method);
    WeakReference<ClassLoader> guest =
        measureBoundary(url, nativeDir + "/libboundary_guest.so", "guest", method);
    retireWhenIdle();
    long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(15);
    while (guest.get() != null || mappedImage("libboundary_guest.so")) {
      if (System.nanoTime() >= deadline) {
        throw new AssertionError("Boundary benchmark Guest image remained mapped");
      }
      System.gc();
      Thread.sleep(20);
    }
  }

  public static void checkOwner(boolean running) {
    int count = 0;
    for (Thread thread : Thread.getAllStackTraces().keySet()) {
      if (thread.getName().equals("BambooGuestOwner") && thread.isAlive()) {
        if (!thread.isDaemon() || thread == Thread.currentThread()) {
          throw new AssertionError("Guest owner must be a separate daemon");
        }
        count++;
      }
    }
    if (count != (running ? 1 : 0)) {
      throw new AssertionError("Unexpected active Guest owner count " + count);
    }
    System.out.println("BAMBOO_GUEST_OWNER active=" + count);
  }

  public static void watchVmExit() {
    Runtime.getRuntime().addShutdownHook(new Thread(() -> {
      checkOwner(true);
      System.out.println("BAMBOO_GUEST_EXIT hook_before_stop=1");
    }, "sdk-check-guest-exit"));
  }

  // With a VM-owned control thread, the thread which started the runtime
  // can itself load, invoke and retire Guest code.
  public static void runOnStarter(String jar, String image) throws Exception {
    checkOwner(true);
    exerciseRuntime(jar, image, true);
  }

  private static void exerciseRuntime(String jar, String image, boolean mixed) throws Exception {
    URL url = Paths.get(jar).toUri().toURL();
    verifyCycle(url, image, 1, mixed);
    verifyCycle(url, image, 2, mixed);
    verifyConcurrentUnload(url, image);
    Codecs.run(Paths.get(jar).getParent(), Paths.get(image).getParent());
    retireWhenIdle();
  }

  public static void run(String jar, String image) throws Throwable {
    Throwable[] failure = {null};
    Thread carrier = new Thread(() -> {
      try {
        exerciseRuntime(jar, image, false);
      } catch (Throwable error) {
        failure[0] = error;
      }
    }, "sdk-test-carrier");
    carrier.start();
    carrier.join();
    if (failure[0] != null) {
      throw failure[0];
    }
  }
}
