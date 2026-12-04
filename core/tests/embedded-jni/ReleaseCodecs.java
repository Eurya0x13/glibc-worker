package probe.snappy;

import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.net.URL;
import java.nio.ByteBuffer;

/** Runs inside one disposable loader with the unmodified codec JAR. */
public final class ReleaseCodecs {
  private static final int SIZE = 4096;
  private static volatile ByteBuffer[] liveBuffers;

  private ReleaseCodecs() {}

  private static Class<?> releaseClass(String name, URL jar) throws Exception {
    ClassLoader owner = ReleaseCodecs.class.getClassLoader();
    Class<?> type = Class.forName(name, true, owner);
    if (type.getClassLoader() != owner
        || !type.getProtectionDomain().getCodeSource().getLocation().sameFile(jar)) {
      throw new AssertionError("Expected the original release class: " + name);
    }
    return type;
  }

  private static int zstd(URL jar, ByteBuffer input, ByteBuffer packed, ByteBuffer output)
      throws Exception {
    Class<?> type = releaseClass("com.github.luben.zstd.Zstd", jar);
    long bound = (Long) type.getMethod("compressBound", long.class).invoke(null, (long) SIZE);
    if (bound <= SIZE || bound > packed.capacity()) {
      throw new AssertionError("Unexpected Zstd compression bound");
    }

    Method compress = type.getMethod(
        "compressUnsafe", long.class, long.class, long.class, long.class, int.class, boolean.class);
    Method decompress =
        type.getMethod("decompressUnsafe", long.class, long.class, long.class, long.class);
    long size = (Long) compress.invoke(
        null, Payload.address(packed), bound, Payload.address(input), (long) SIZE, 3, true);
    if (size <= 0 || size >= SIZE
        || (Long) decompress.invoke(
               null, Payload.address(output), (long) SIZE, Payload.address(packed), size)
            != SIZE) {
      throw new AssertionError("Zstd round trip failed");
    }

    Method error = type.getMethod("getErrorName", long.class);
    String name = (String) error.invoke(null, -1L);
    if (name.isEmpty() || name.equals(error.invoke(null, 0L))) {
      throw new AssertionError("Zstd JNI error callback returned an invalid name");
    }
    return (int) size;
  }

  private static Object instance(Class<?> type) throws Exception {
    Field instance = type.getDeclaredField("INSTANCE");
    instance.setAccessible(true);
    return instance.get(null);
  }

  private static int lz4(URL jar, ByteBuffer input, ByteBuffer packed, ByteBuffer output)
      throws Exception {
    Class<?> compressor = releaseClass("net.jpountz.lz4.LZ4JNICompressor", jar);
    Class<?> decompressor = releaseClass("net.jpountz.lz4.LZ4JNISafeDecompressor", jar);
    Class<?>[] arguments = {
        ByteBuffer.class, int.class, int.class, ByteBuffer.class, int.class, int.class};
    Method compress = compressor.getMethod("compress", arguments);
    Method decompress = decompressor.getMethod("decompress", arguments);
    compress.setAccessible(true);
    decompress.setAccessible(true);

    int size = (Integer) compress.invoke(
        instance(compressor), input, 0, SIZE, packed, 0, packed.capacity());
    if (size <= 0 || size >= SIZE
        || (Integer) decompress.invoke(instance(decompressor), packed, 0, size, output, 0, SIZE)
            != SIZE) {
      throw new AssertionError("LZ4 round trip failed");
    }
    return size;
  }

  public static String run(String mode, String unused, URL jar) throws Exception {
    ByteBuffer input = ByteBuffer.allocateDirect(SIZE);
    ByteBuffer packed = ByteBuffer.allocateDirect(SIZE * 2);
    ByteBuffer output = ByteBuffer.allocateDirect(SIZE);
    for (int i = 0; i < SIZE; ++i) {
      input.put(i, (byte) (i % 17));
    }

    int compressed;
    try {
      compressed =
          mode.equals("zstd") ? zstd(jar, input, packed, output) : lz4(jar, input, packed, output);
      if (!input.equals(output)) {
        throw new AssertionError("Decoded bytes differ from input");
      }
    } finally {
      // Publish after the raw addresses are no longer in use on Java 8 too.
      liveBuffers = new ByteBuffer[] {input, packed, output};
      liveBuffers = null;
    }
    return "mode=" + mode + " roundtrip_bytes=" + SIZE + " compressed_bytes=" + compressed;
  }
}
