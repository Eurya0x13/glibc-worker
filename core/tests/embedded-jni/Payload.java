package probe.snappy;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.lang.ref.WeakReference;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.Buffer;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.security.MessageDigest;
import java.util.HashSet;
import java.util.Set;
import java.util.concurrent.TimeUnit;
import java.util.jar.JarEntry;
import java.util.jar.JarFile;
import java.util.regex.Pattern;
import org.xerial.snappy.OSInfo;
import org.xerial.snappy.Snappy;
import org.xerial.snappy.SnappyLoader;
import org.xerial.snappy.SnappyNative;
import sun.misc.Unsafe;

public final class Payload {
  // The coordinator is loaded by the system loader. Its strong reference
  // keeps HotSpot from unloading the DSO before the carrier exits.
  private static volatile ClassLoader carrierLoader;
  private static WeakReference<ClassLoader> lastLoader;
  private static volatile ByteBuffer liveBuffer;

  static final Unsafe MEMORY;
  private static final long ADDRESS;

  static {
    try {
      Field field = Unsafe.class.getDeclaredField("theUnsafe");
      field.setAccessible(true);
      MEMORY = (Unsafe) field.get(null);
      ADDRESS = MEMORY.objectFieldOffset(Buffer.class.getDeclaredField("address"));
    } catch (ReflectiveOperationException failure) {
      throw new ExceptionInInitializerError(failure);
    }
  }

  static long address(ByteBuffer buffer) {
    long address = MEMORY.getLong(buffer, ADDRESS);
    if (!buffer.isDirect() || address == 0) {
      throw new IllegalArgumentException("Expected a direct buffer with a native address");
    }
    return address;
  }

  private static void keepAlive(ByteBuffer input, ByteBuffer output) {
    // Publish the buffers after their raw addresses are no longer in use.
    // Java 8 has no Reference.reachabilityFence.
    liveBuffer = input;
    liveBuffer = output;
    liveBuffer = null;
  }

  public static int workerReply(int value) {
    if (!Thread.currentThread().getName().equals("gw-worker-host") || value != 41) {
      throw new AssertionError("Unexpected worker callback carrier or payload");
    }
    return value * 2 + 1;
  }

  public static int carrierSignalReply(Thread expected, int value) {
    if (Thread.currentThread() != expected || value != 41) {
      throw new AssertionError("Unexpected Java thread after Guest signal");
    }
    return value * 2 + 1;
  }

  public static int javaSignalReply(Thread expected, int value) throws Exception {
    int reply = carrierSignalReply(expected, value);
    Class<?> work = Class.forName("probe.snappy.Payload$Workload", true, carrierLoader);
    work.getMethod("checkCallback").invoke(null);
    return reply;
  }

  /** Called inside the Guest backend's actual load callback on the HotSpot carrier. */
  public static int currentLoadEntry() {
    int route = 0;
    boolean snappy = false;
    int codec = 0;
    for (StackTraceElement frame : Thread.currentThread().getStackTrace()) {
      String owner = frame.getClassName(), method = frame.getMethodName();
      if (owner.equals("java.lang.System")) {
        if (method.equals("load")) {
          route |= 1;
        } else if (method.equals("loadLibrary")) {
          route |= 2;
        }
      } else if (owner.equals("org.xerial.snappy.SnappyLoader")
          && method.equals("loadNativeLibrary")) {
        snappy = true;
      } else if (method.equals("load") && owner.equals("com.github.luben.zstd.util.Native")) {
        codec = 3;
      } else if (method.equals("load") && owner.equals("net.jpountz.util.Native")) {
        codec = 4;
      }
    }
    if (codec != 0) {
      return route == 1 ? codec : 0;
    }
    return snappy && (route == 1 || route == 2) ? route : 0;
  }

  private static String invoke(URLClassLoader loader, String mode, String dso, URL originalJar)
      throws Exception {
    boolean codec = mode.equals("lz4") || mode.equals("zstd");
    Class<?> work = Class.forName(
        codec ? "probe.snappy.ReleaseCodecs" : "probe.snappy.Payload$Workload", true, loader);
    if (work.getClassLoader() != loader) {
      throw new AssertionError("Workload did not use the disposable loader");
    }
    try {
      return (String) work.getMethod("run", String.class, String.class, URL.class)
          .invoke(null, mode, dso, originalJar);
    } catch (InvocationTargetException failure) {
      Throwable cause = failure.getCause();
      if (cause instanceof Exception) {
        throw (Exception) cause;
      }
      if (cause instanceof Error) {
        throw (Error) cause;
      }
      throw failure;
    }
  }

  public static String run(String mode, String dso, String originalJar) throws Exception {
    File jar = new File(originalJar);
    if (!jar.isAbsolute() || !jar.isFile()) {
      throw new IllegalArgumentException("Expected an absolute original JAR path");
    }
    if (!"bundled".equals(mode) && !"lz4".equals(mode) && !"zstd".equals(mode)) {
      File module = new File(dso);
      if (!module.isAbsolute() || !module.isFile()) {
        throw new IllegalArgumentException("Expected the selected standalone DSO");
      }
    }
    URL payload = Payload.class.getProtectionDomain().getCodeSource().getLocation();
    URL[] urls = {payload, jar.toURI().toURL()};
    ClassLoader platform = ClassLoader.getSystemClassLoader().getParent();
    try (URLClassLoader loader = new URLClassLoader(urls, platform)) {
      lastLoader = new WeakReference<>(loader);
      carrierLoader = loader;
      return invoke(loader, mode, dso, urls[1]);
    }
  }

  public static boolean awaitUnload() throws InterruptedException {
    if (carrierLoader == null || lastLoader == null) {
      return false;
    }
    // The embedded caller has retired the carrier before entering this method.
    carrierLoader = null;

    long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(10);
    do {
      System.gc();
      if (lastLoader.get() == null) {
        return true;
      }
      Thread.sleep(50);
    } while (System.nanoTime() < deadline);
    return false;
  }

  public static void main(String[] args) throws Exception {
    String result = run(args[0], args[1], args[2]);
    System.gc();
    if (lastLoader.get() == null) {
      throw new AssertionError("Guest owner collected before carrier release");
    }
    if (!awaitUnload()) {
      throw new AssertionError("Disposable class loader was retained");
    }
    System.out.println(result + " loader_collected=true");
  }

  /** Loaded alongside the unmodified release JAR in the disposable class loader. */
  public static final class Workload {
    private static void require(boolean ok, String description) {
      if (!ok) {
        throw new AssertionError(description);
      }
    }

    private static void decode(long src, long dst, ByteBuffer output, int value)
        throws IOException {
      require(Snappy.isValidCompressedBuffer(src, 1, 6), "valid buffer");
      long size = Snappy.uncompressedLength(src + 1, 6);
      require(size == 7 && size <= output.capacity() - 2, "uncompressed size");
      require(Snappy.rawUncompress(src + 1, 6, dst + 1) == size, "decoded size");
      for (int i = 1; i <= size; ++i) {
        require(output.get(i) == value, "decoded byte " + i);
      }
      require(output.get(0) == 44 && output.get(8) == 55, "output guards");
    }

    private static void rejectTruncated(long src, long dst) throws IOException {
      require(!Snappy.isValidCompressedBuffer(src, 1, 5), "truncated input");
      rejectDecode(src, dst);
    }

    public static void checkCallback() throws Exception {
      ByteBuffer input = ByteBuffer.allocateDirect(7);
      input.put(new byte[] {99, 7, 0, 'a', 22, 1, 0});
      ByteBuffer output = ByteBuffer.allocateDirect(9);
      try {
        rejectDecode(address(input), address(output));
      } finally {
        keepAlive(input, output);
      }
    }

    private static void rejectDecode(long src, long dst) throws IOException {
      try {
        Snappy.rawUncompress(src + 1, 5, dst + 1);
        throw new AssertionError("Truncated block decoded");
      } catch (IOException failure) {
        require(failure.getClass() == IOException.class, "exception class");
        require("FAILED_TO_UNCOMPRESS(5)".equals(failure.getMessage()), "exception code");
        boolean callback = false, nativeFrame = false;
        for (StackTraceElement frame : failure.getStackTrace()) {
          if (frame.getClassName().equals(SnappyNative.class.getName())) {
            callback |= frame.getMethodName().equals("throw_error");
            nativeFrame |= frame.getMethodName().equals("rawUncompress") && frame.isNativeMethod();
          }
        }
        require(callback && nativeFrame, "Snappy JNI callback stack");
      }
    }

    private static final String[] SNAPPY_OVERRIDES = {SnappyLoader.KEY_SNAPPY_LIB_PATH,
        SnappyLoader.KEY_SNAPPY_LIB_NAME, SnappyLoader.KEY_SNAPPY_USE_SYSTEMLIB,
        SnappyLoader.KEY_SNAPPY_DISABLE_BUNDLED_LIBS, SnappyLoader.KEY_SNAPPY_PUREJAVA,
        SnappyLoader.KEY_SNAPPY_TEMPDIR};

    private static Set<String> beforeExtraction(File directory) {
      for (String key : SNAPPY_OVERRIDES) {
        System.clearProperty(key);
      }
      require(directory.isAbsolute(), "Expected absolute java.io.tmpdir");
      Set<String> existing = new HashSet<>();
      String[] files = directory.list();
      if (files != null) {
        for (String file : files) {
          existing.add(file);
        }
      }
      return existing;
    }

    private static String extractedSource(URL originalJar, File directory, Set<String> existing)
        throws Exception {
      // SnappyLoader's private field is verified against the pinned upstream JAR. A null
      // value means it fell back to System.loadLibrary, even when that external DSO works.
      Field source = SnappyLoader.class.getDeclaredField("nativeLibFile");
      source.setAccessible(true);
      File extracted = (File) source.get(null);
      require(extracted != null, "Snappy used the system-library fallback");
      Path image = extracted.toPath();
      require(Files.isRegularFile(image, LinkOption.NOFOLLOW_LINKS)
              && Files.isSameFile(image.getParent(), directory.toPath()),
          "extracted image outside java.io.tmpdir");
      require(!existing.contains(extracted.getName())
              && extracted.getName().matches("snappy-" + Pattern.quote(SnappyLoader.getVersion())
                  + "-[0-9a-f]{8}(?:-[0-9a-f]{4}){3}"
                  + "-[0-9a-f]{12}-libsnappyjava\\.so"),
          "expected newly extracted release library");
      for (String key : SNAPPY_OVERRIDES) {
        require(System.getProperty(key) == null, "Unexpected Snappy override: " + key);
      }

      String platform = OSInfo.getNativeLibFolderPathForCurrentOS();
      String resource =
          "org/xerial/snappy/native/" + platform + "/" + System.mapLibraryName("snappyjava");
      MessageDigest sha = MessageDigest.getInstance("SHA-256");
      byte[] fingerprint;
      try (JarFile jar = new JarFile(new File(originalJar.toURI()))) {
        JarEntry elf = jar.getJarEntry(resource);
        require(elf != null && !elf.isDirectory(), "Missing original native resource " + resource);
        try (InputStream stream = jar.getInputStream(elf)) {
          byte[] buffer = new byte[8192];
          int count;
          while ((count = stream.read(buffer)) != -1) {
            sha.update(buffer, 0, count);
          }
          fingerprint = sha.digest();
        }
      }
      require(MessageDigest.isEqual(fingerprint, sha.digest(Files.readAllBytes(image))),
          "Extracted image differs from " + resource);
      StringBuilder hex = new StringBuilder();
      for (byte value : fingerprint) {
        hex.append(Character.forDigit((value & 255) >>> 4, 16));
        hex.append(Character.forDigit(value & 15, 16));
      }
      return "resource=" + platform + " extracted_sha256=" + hex;
    }

    public static String run(String mode, String dso, URL originalJar) throws Exception {
      if (!"bundled".equals(mode) || !"1".equals(System.getenv("GW_SNAPPY_LINUX_RESOURCE"))) {
        return runWithSelectedResource(mode, dso, originalJar);
      }

      // Select the packaged Linux 64-bit image on an Android-hosted JRE.
      String originalName = System.getProperty("java.runtime.name");
      System.setProperty("java.runtime.name", "OpenJDK Runtime Environment");
      try {
        String platform = OSInfo.getNativeLibFolderPathForCurrentOS();
        require(platform.equals("Linux/aarch64") || platform.equals("Linux/x86_64"),
            "Expected the matching Linux JNI resource");
        return runWithSelectedResource(mode, dso, originalJar)
            + " selected=" + platform.substring("Linux/".length());
      } finally {
        System.setProperty("java.runtime.name", originalName);
      }
    }

    private static String runWithSelectedResource(String mode, String dso, URL originalJar)
        throws Exception {
      boolean bundled = mode.equals("bundled"), logical = mode.equals("logical");
      require(bundled || logical || mode.equals("absolute"), "unknown load mode");
      File temp = new File(System.getProperty("java.io.tmpdir"));
      Set<String> existing = null;
      if (bundled) {
        existing = beforeExtraction(temp);
      } else {
        File module = new File(dso);
        if (logical) {
          require(module.getName().equals(System.mapLibraryName("snappyjava")), "logical filename");
        }
        System.setProperty("org.xerial.snappy.use.systemlib", Boolean.toString(logical));
        System.setProperty("org.xerial.snappy.disable.bundled.libs", "false");
        System.setProperty("org.xerial.snappy.lib.path", module.getParent());
        System.setProperty("org.xerial.snappy.lib.name", module.getName());
      }

      ByteBuffer input = ByteBuffer.allocateDirect(7);
      input.put(new byte[] {99, 7, 0, 'a', 22, 1, 0});
      ByteBuffer output = ByteBuffer.allocateDirect(9);
      output.put(0, (byte) 44);
      output.put(8, (byte) 55);
      long src = address(input), dst = address(output);
      try {
        decode(src, dst, output, 'a');
        for (Class<?> type :
            new Class<?>[] {Snappy.class, SnappyLoader.class, SnappyNative.class}) {
          require(type.getClassLoader() == Workload.class.getClassLoader(), "Snappy loader");
          require(type.getProtectionDomain().getCodeSource().getLocation().sameFile(originalJar),
              "Original JAR for " + type.getName());
        }
        rejectTruncated(src, dst);
        input.put(3, (byte) 'b');
        decode(src, dst, output, 'b');
      } finally {
        keepAlive(input, output);
      }
      String extra = "";
      if (bundled) {
        extra = " " + extractedSource(originalJar, temp, existing) + " " + Overloads.run();
      }
      return "mode=" + mode
          + " decoded=7 exception=java.io.IOException error=FAILED_TO_UNCOMPRESS(5) "
          + "callback=SnappyNative.throw_error retry=7" + extra;
    }
  }
}
