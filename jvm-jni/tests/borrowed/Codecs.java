package probe.borrowed;

import java.lang.ref.WeakReference;
import java.lang.reflect.Method;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.Random;
import java.util.concurrent.TimeUnit;

final class Codecs {
  private static volatile ByteBuffer[] liveBuffers;

  private Codecs() {}

  private static byte[] roundTrip(ClassLoader loader, String codec, byte[] input) throws Exception {
    if ("lz4".equals(codec)) {
      Class<?> factory = loader.loadClass("net.jpountz.lz4.LZ4Factory");
      Object instance = factory.getMethod("nativeInstance").invoke(null);
      Object compressor = factory.getMethod("fastCompressor").invoke(instance);
      Object decompressor = factory.getMethod("safeDecompressor").invoke(instance);
      Class<?> compression = loader.loadClass("net.jpountz.lz4.LZ4Compressor");
      byte[] packed =
          (byte[]) compression.getMethod("compress", byte[].class).invoke(compressor, input);
      Class<?> decompression = loader.loadClass("net.jpountz.lz4.LZ4SafeDecompressor");
      return (byte[]) decompression.getMethod("decompress", byte[].class, int.class)
          .invoke(decompressor, packed, input.length);
    }

    boolean snappy = "snappy".equals(codec);
    Class<?> api =
        loader.loadClass(snappy ? "org.xerial.snappy.Snappy" : "com.github.luben.zstd.Zstd");
    byte[] packed = (byte[]) api.getMethod("compress", byte[].class).invoke(null, input);
    if (snappy) {
      return (byte[]) api.getMethod("uncompress", byte[].class).invoke(null, packed);
    }
    return (byte[]) api.getMethod("decompress", byte[].class, int.class)
        .invoke(null, packed, input.length);
  }

  private static WeakReference<ClassLoader> invoke(Path jar, String codec, String image)
      throws Exception {
    byte[] input = new byte[64 * 1024];
    for (int i = 0; i < input.length; i++) {
      input[i] = (byte) ((i / 15) ^ i);
    }

    // Snappy maps any runtime name containing Android to its 32-bit ARM
    // resource. Select its Linux branch and leave extraction to the JAR.
    boolean snappy = "snappy".equals(codec);
    String runtime = System.getProperty("java.runtime.name");
    if (snappy) {
      System.setProperty("java.runtime.name", "OpenJDK Runtime Environment");
    }
    try (URLClassLoader loader =
             new URLClassLoader(new URL[] {jar.toUri().toURL()}, Codecs.class.getClassLoader())) {
      if (!Arrays.equals(input, roundTrip(loader, codec, input)) || !Payload.mappedImage(image)) {
        throw new AssertionError("Original JNI image did not round-trip " + codec);
      }
      if (snappy && "aarch64".equals(System.getProperty("os.arch"))) {
        runSnappySignal(loader);
      }
      if ("zstd".equals(codec)) {
        runZstdAddresses(loader);
      }
      return new WeakReference<>(loader);
    } finally {
      if (snappy) {
        if (runtime == null) {
          System.clearProperty("java.runtime.name");
        } else {
          System.setProperty("java.runtime.name", runtime);
        }
      }
    }
  }

  private static void runZstdAddresses(ClassLoader loader) throws Exception {
    Class<?> api = loader.loadClass("com.github.luben.zstd.Zstd");
    final int size = 4096;
    ByteBuffer input = ByteBuffer.allocateDirect(size);
    ByteBuffer output = ByteBuffer.allocateDirect(size);
    long bound = (Long) api.getMethod("compressBound", long.class).invoke(null, (long) size);
    if (bound <= size || bound > 2 * size) {
      throw new AssertionError("Unexpected Zstd compression bound " + bound);
    }

    ByteBuffer packed = ByteBuffer.allocateDirect((int) bound);
    for (int i = 0; i < size; i++) {
      input.put(i, (byte) (i % 17));
    }
    long inputAddress = Payload.bufferAddress(input);
    long outputAddress = Payload.bufferAddress(output);
    long packedAddress = Payload.bufferAddress(packed);
    if (inputAddress == 0 || outputAddress == 0 || packedAddress == 0) {
      throw new AssertionError("Zstd expects three direct buffer addresses");
    }

    Method compress = api.getMethod(
        "compressUnsafe", long.class, long.class, long.class, long.class, int.class, boolean.class);
    Method decompress =
        api.getMethod("decompressUnsafe", long.class, long.class, long.class, long.class);
    long packedSize;
    try {
      packedSize =
          (Long) compress.invoke(null, packedAddress, bound, inputAddress, (long) size, 3, true);
      if (packedSize <= 0 || packedSize >= size
          || (Long) decompress.invoke(null, outputAddress, (long) size, packedAddress, packedSize)
              != size
          || !input.equals(output)) {
        throw new AssertionError("Zstd raw JNI address round-trip failed");
      }
    } finally {
      // Keep the buffers reachable past the final native address use on Java 8 as well.
      liveBuffers = new ByteBuffer[] {input, packed, output};
      liveBuffers = null;
    }

    Method errorName = api.getMethod("getErrorName", long.class);
    String failure = (String) errorName.invoke(null, -1L);
    if (failure.isEmpty() || failure.equals(errorName.invoke(null, 0L))) {
      throw new AssertionError("Zstd JNI returned an invalid error name");
    }
    System.out.println("Zstd raw JNI address round-trip passed " + size + "/" + packedSize);
  }

  private static void runSnappySignal(ClassLoader loader) throws Exception {
    Class<?> api = loader.loadClass("org.xerial.snappy.SnappyNative");
    Object codec = api.getConstructor().newInstance();
    Method compress = api.getMethod(
        "rawCompress", ByteBuffer.class, int.class, int.class, ByteBuffer.class, int.class);
    Method decompress = api.getMethod(
        "rawUncompress", ByteBuffer.class, int.class, int.class, ByteBuffer.class, int.class);
    int size = 1024 * 1024;
    byte[] data = new byte[size + 2];
    new Random(0x4c20199L + size).nextBytes(data);
    // Restart the hash scan after matches at nonzero offsets in each block.
    // Pure noise can repeatedly leave the hash loop's x18 equal to a Host
    // register value, which does not prove that the signal restored it.
    for (int offset = 1; offset < size; offset += 1024) {
      Arrays.fill(data, offset, offset + 128, (byte) (offset / 1024));
    }
    ByteBuffer input = ByteBuffer.allocateDirect(data.length);
    input.put(data).clear();
    ByteBuffer encoded = ByteBuffer.allocateDirect(34 + size + size / 6);
    ByteBuffer decoded = ByteBuffer.allocateDirect(data.length);
    int baseline = (Integer) compress.invoke(codec, input, 1, size, encoded, 1);
    byte[] packed = new byte[baseline];
    encoded.position(1);
    encoded.get(packed);
    ByteBuffer reference = ByteBuffer.wrap(packed);
    input.position(1).limit(1 + size);

    int error = Payload.snappySignal(true);
    if (error != 0) {
      throw new AssertionError("Could not start Snappy signal sampler " + error);
    }
    int hits;
    try {
      for (int i = 0; i < 1024; i++) {
        encoded.clear();
        decoded.clear();
        int length = (Integer) compress.invoke(codec, input, 1, size, encoded, 1);
        encoded.position(1).limit(1 + length);
        if (length != baseline || !reference.equals(encoded)) {
          throw new AssertionError("Snappy compressed bytes changed under signal delivery");
        }
        int output = (Integer) decompress.invoke(codec, encoded, 1, length, decoded, 1);
        decoded.position(1).limit(1 + output);
        if (output != size || !input.equals(decoded)) {
          throw new AssertionError("Snappy direct data changed under signal delivery");
        }
      }
    } finally {
      hits = Payload.snappySignal(false);
    }
    if (hits < 8) {
      throw new AssertionError("Too few live x18 recoveries through ART " + hits);
    }
    System.out.println("Snappy direct JNI and ART signal recovery passed " + hits);
  }

  static void run(Path files) throws Exception {
    for (String codec : new String[] {"snappy", "lz4", "zstd"}) {
      Path jar = files.resolve(codec + ".jar");
      if (!Files.isRegularFile(jar)) {
        continue;
      }

      String image = "libtrial_" + codec + ".so";
      // The pinned ARM64 Snappy image binds a GNU-unique C++ symbol.
      // https://sourceware.org/git/?p=glibc.git;a=blob;f=elf/dl-lookup.c;hb=glibc-2.41
      boolean staysMapped =
          "snappy".equals(codec) && "aarch64".equals(System.getProperty("os.arch"));
      for (int cycle = 0; cycle < 2; cycle++) {
        long lastHandle = Payload.lastGuestHandle();
        WeakReference<ClassLoader> loader = invoke(jar, codec, image);
        long handle = Payload.lastGuestHandle();
        if (handle == 0 || handle == lastHandle) {
          throw new AssertionError("Original JNI image did not open a new Guest handle " + codec);
        }

        long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(15);
        while (loader.get() != null || !Payload.retiredGuestHandle(handle)
            || Payload.mappedImage(image) != staysMapped) {
          if (System.nanoTime() >= deadline) {
            throw new AssertionError("Original JNI image did not complete retirement " + codec);
          }
          System.gc();
          Thread.sleep(20);
        }
        Payload.retireWhenIdle();
      }
      System.out.println(
          "Original JNI round-trip and reload passed " + codec + ", resident=" + staysMapped);
    }
  }
}
