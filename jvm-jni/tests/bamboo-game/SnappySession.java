package dev.bamboo.test.gameprocess;

import java.io.File;
import java.lang.ref.Reference;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.Buffer;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.MessageDigest;
import java.time.Duration;
import java.util.Arrays;
import java.util.HexFormat;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.Executor;
import java.util.concurrent.TimeUnit;
import net.fabricmc.api.ClientModInitializer;
import net.fabricmc.loader.api.FabricLoader;
import sun.misc.Unsafe;

public final class SnappySession implements ClientModInitializer {
  private static final String NATIVE_SHA256 =
      "d2540392eb2d856e425685a0314d0a6d641379ecd74d7d7f1475391d90fb1e54";
  private static final String JAR_SHA256 =
      "1c03ce77b3f2e926c25a952612e372404d80bc88c6c8052bede964804fabd732";
  private static final Path SNAPPY_JAR = Path.of("bamboo-snappy-qa.jar");
  private static final Path COMMAND = Path.of("bamboo-snappy-qa.request");
  private static final Path RESULT = Path.of("bamboo-snappy-qa.result");

  private Method compress;
  private Method uncompress;
  private Method addressDecode;
  private Method evidence;
  private Method probeSignals;
  private Method retireCarrier, closeProbe, closeState, unloaded;

  @Override
  public void onInitializeClient() {
    try {
      if (!JAR_SHA256.equals(digest(SNAPPY_JAR))) {
        throw new AssertionError("Expected the original Snappy JAR");
      }
      URLClassLoader snappy = new URLClassLoader(
          new URL[] {SNAPPY_JAR.toUri().toURL()}, ClassLoader.getPlatformClassLoader());
      Class<?> api = Class.forName("org.xerial.snappy.Snappy", false, snappy);
      compress = api.getMethod("compress", byte[].class);

      uncompress = api.getMethod("uncompress", byte[].class);
      addressDecode = api.getMethod("rawUncompress", long.class, long.class, long.class);
      Class<?> bridge =
          Class.forName("dev.bamboo.game.GlibcWorker", false, ClassLoader.getSystemClassLoader());
      evidence = bridge.getMethod("evidence");
      probeSignals = bridge.getMethod("probeSignals");
      retireCarrier = bridge.getMethod("retireCarrier");
      closeProbe = bridge.getMethod("closeProbe");
      closeState = bridge.getMethod("closeState");
      unloaded = bridge.getMethod("unloaded");
      Method attachSignals = bridge.getMethod("attachSignals");

      String runtime = System.getProperty("java.runtime.name");
      try {
        if (runtime.contains("Android") && "aarch64".equals(System.getProperty("os.arch"))) {
          System.setProperty("java.runtime.name", "OpenJDK Runtime Environment");
        }
        System.out.println("BAMBOO_GAME_PROCESS loading original Snappy");
        roundTrip();
      } finally {
        System.setProperty("java.runtime.name", runtime);
      }

      Class<?> loader = Class.forName("org.xerial.snappy.SnappyLoader", true, snappy);
      Field loaded = loader.getDeclaredField("nativeLibFile");
      loaded.setAccessible(true);
      File nativeFile = (File) loaded.get(null);
      if (nativeFile == null) {
        throw new AssertionError("Snappy did not extract a bundled library");
      }
      String sha256 = digest(nativeFile.toPath());
      if (!NATIVE_SHA256.equals(sha256)) {
        throw new AssertionError("Unexpected bundled Snappy image " + sha256);
      }

      System.out.println("BAMBOO_GAME_PROCESS attaching Guest signals");
      requireSuccess(attachSignals, "attach Guest signals");
      System.out.println("BAMBOO_GAME_PROCESS probing Guest signals");
      requireSuccess(probeSignals, "startup signal probe");
      roundTrip();
      recordEvidence("startup");
      Thread probe = new Thread(this::awaitWorldProbe, "Bamboo GNU JNI verification");
      probe.setDaemon(true);
      probe.start();
    } catch (Exception failure) {
      throw new IllegalStateException("Snappy JNI startup check failed", failure);
    }
  }

  private void awaitWorldProbe() {
    long expires = System.nanoTime() + Duration.ofMinutes(10).toNanos();
    try {
      while (System.nanoTime() < expires) {
        if (Files.deleteIfExists(COMMAND)) {
          var mappings = FabricLoader.getInstance().getMappingResolver();
          String name = mappings.mapClassName("intermediary", "net.minecraft.class_310");
          String getter = mappings.mapMethodName("intermediary", "net.minecraft.class_310",
              "method_1551", "()Lnet/minecraft/class_310;");
          Executor client = (Executor) Class.forName(name).getMethod(getter).invoke(null);
          CompletableFuture<Void> world = new CompletableFuture<>();
          client.execute(() -> {
            try {
              requireSuccess(probeSignals, "in-world signal probe");
              roundTrip();
              unloadDuringSignal();
              recordEvidence("world");
              world.complete(null);
            } catch (Throwable failure) {
              world.completeExceptionally(failure);
            }
          });
          world.get(30, TimeUnit.SECONDS);
          return;
        }
        Thread.sleep(200);
      }
    } catch (Exception failure) {
      failure.printStackTrace();
    }
  }

  private void unloadDuringSignal() throws Exception {
    CompletableFuture<Void> closing = new CompletableFuture<>();
    Thread collector = new Thread(() -> {
      try {
        long end = System.nanoTime() + Duration.ofSeconds(12).toNanos();
        while (System.nanoTime() < end) {
          int state = (int) closeState.invoke(null);
          if (state == 3) {
            closing.complete(null);
            return;
          }
          if (state == 2) {
            compress = uncompress = addressDecode = null;
            System.gc();
          }
          Thread.sleep(10);
        }
        throw new IllegalStateException("HotSpot did not close the DSO during the Guest handler");
      } catch (Throwable failure) {
        closing.completeExceptionally(failure);
      }
    }, "Bamboo GNU JNI unload");
    collector.start();

    requireSuccess(closeProbe, "handler overlapping ClassLoader unload");
    closing.get(2, TimeUnit.SECONDS);
    requireSuccess(retireCarrier, "retire Guest signals");

    long end = System.nanoTime() + Duration.ofSeconds(5).toNanos();
    while (!(boolean) unloaded.invoke(null)) {
      if (System.nanoTime() >= end) {
        throw new IllegalStateException("Guest DSO was not retired after handler return");
      }
      Thread.sleep(10);
    }
  }

  private static void requireSuccess(Method method, String operation) throws Exception {
    int error = (int) method.invoke(null);
    if (error != 0) {
      throw new IllegalStateException(operation + " failed with " + error);
    }
  }

  private void roundTrip() throws Exception {
    byte[] expected = new byte[64 * 1024];
    for (int i = 0; i < expected.length; i++) {
      expected[i] = (byte) (i ^ (i >>> 8));
    }
    byte[] encoded = (byte[]) compress.invoke(null, (Object) expected);
    byte[] decoded = (byte[]) uncompress.invoke(null, (Object) encoded);

    ByteBuffer input = ByteBuffer.allocateDirect(encoded.length);
    ByteBuffer output = ByteBuffer.allocateDirect(expected.length);
    input.put(encoded);
    try {
      long size =
          (long) addressDecode.invoke(null, address(input), (long) encoded.length, address(output));
      if (size != expected.length || !output.equals(ByteBuffer.wrap(expected))) {
        throw new AssertionError("Borrowed carrier decode failed");
      }
    } finally {
      Reference.reachabilityFence(input);
      Reference.reachabilityFence(output);
    }
    if (!Arrays.equals(expected, decoded)) {
      throw new AssertionError("Original Snappy JNI round trip failed");
    }
  }

  private static long address(ByteBuffer buffer) throws Exception {
    Field field = Unsafe.class.getDeclaredField("theUnsafe");
    field.setAccessible(true);
    Unsafe memory = (Unsafe) field.get(null);
    long offset = memory.objectFieldOffset(Buffer.class.getDeclaredField("address"));
    return memory.getLong(buffer, offset);
  }

  private static String digest(Path path) throws Exception {
    byte[] bytes = Files.readAllBytes(path);
    return HexFormat.of().formatHex(MessageDigest.getInstance("SHA-256").digest(bytes));
  }

  private void recordEvidence(String phase) throws Exception {
    String maps = Files.readString(Path.of("/proc/self/maps"));
    boolean art = maps.contains("/libart.so");
    boolean hotspot = maps.contains("/libjvm.so");
    boolean bridge = maps.contains("/libembeddedload.so");
    if (!art || !hotspot || !bridge) {
      throw new AssertionError(
          "Missing mapped component: ART=" + art + " HotSpot=" + hotspot + " bridge=" + bridge);
    }
    String result = "phase=" + phase + " pid=" + ProcessHandle.current().pid() + " art=" + art
        + " hotspot=" + hotspot + " bridge=" + bridge + " snappy_sha256=" + NATIVE_SHA256;
    String counters = (String) evidence.invoke(null);
    if (!counters.contains("load_entry=1 loads=1") || !counters.endsWith("errors=0")
        || counters.contains("tls_checks=0") || counters.contains("address_decode=0")) {
      throw new AssertionError("Borrowed carrier not verified: " + counters);
    }
    if ("world".equals(phase)) {
      result += " handler_overlapped_unload=true module_stale=" + unloaded.invoke(null);
    }
    result += " guest=true backend=borrowed-carrier signals=PASS " + counters;
    Files.writeString(Path.of("bamboo-snappy-qa." + phase + ".maps"),
        maps.lines()
            .filter(line
                -> line.contains("libjvm.so") || line.contains("libart.so")
                    || line.contains("libembeddedload.so") || line.contains("trial_")
                    || line.contains("libsnappyjava") || line.contains("libc.so.6"))
            .reduce("", (left, right) -> left + right + "\n"));
    Files.writeString(RESULT, result + "\n");
    System.out.println("BAMBOO_GAME_PROCESS " + result);
  }
}
