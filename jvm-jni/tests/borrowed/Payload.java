package probe.borrowed;

import java.lang.ref.WeakReference;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.file.Path;

public final class Payload {
  private static native long hostTp();
  private static native int hostTid();
  private static native int reportDescriptor();
  private static native int unloaded();
  private static native boolean mapped();
  private static native int retireCarrier();
  private static int initialized;

  private Payload() {}

  public static int onLoad() {
    initialized++;
    return reportDescriptor();
  }

  public static long callback(long expectedTp, int expectedTid, long result) {
    if (hostTp() != expectedTp || hostTid() != expectedTid) {
      throw new AssertionError("JNI callback changed carrier");
    }
    return result;
  }

  private static WeakReference<ClassLoader> invoke(URL jar, String image, boolean absolute)
      throws Exception {
    try (URLClassLoader loader =
             new URLClassLoader(new URL[] {jar}, Payload.class.getClassLoader())) {
      Class<?> methods = Class.forName("probe.borrowed.NativeMethods", true, loader);
      long reply =
          (Long) methods.getMethod("exercise", String.class, boolean.class, long.class, int.class)
              .invoke(null, image, absolute, hostTp(), hostTid());
      if (reply != 1042 || !mapped()) {
        throw new AssertionError("Guest dispatch result " + reply);
      }
      return new WeakReference<>(loader);
    }
  }

  private static void verifyCycle(URL jar, String image, int cycle) throws Exception {
    WeakReference<ClassLoader> weak = invoke(jar, image, cycle == 1);
    if (initialized != cycle) {
      throw new AssertionError("JNI_OnLoad count " + initialized);
    }

    long deadline = System.nanoTime() + 15_000_000_000L;
    while (weak.get() != null || unloaded() != cycle || mapped()) {
      if (System.nanoTime() >= deadline) {
        throw new AssertionError("Library did not unload in cycle " + cycle + " collected="
            + (weak.get() == null) + " unloads=" + unloaded() + " mapped=" + mapped());
      }
      System.gc();
      Thread.sleep(20);
    }
  }

  public static void run(String jar, String image) throws Throwable {
    Throwable[] failure = {null};
    Thread carrier = new Thread(() -> {
      try {
        URL url = Path.of(jar).toUri().toURL();
        verifyCycle(url, image, 1);
        verifyCycle(url, image, 2);
        if (retireCarrier() != 0) {
          throw new AssertionError("Cannot retire the JNI carrier");
        }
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
