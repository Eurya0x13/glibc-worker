package probe.borrowed;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.lang.ref.WeakReference;
import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.Random;
import java.util.concurrent.CyclicBarrier;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;
import java.util.zip.CRC32;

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

  private static WeakReference<ClassLoader> invoke(
      Path jar, String codec, String image, boolean benchmark) throws Exception {
    byte[] input = new byte[64 * 1024];
    for (int i = 0; i < input.length; i++) {
      input[i] = (byte) ((i / 15) ^ i);
    }

    // Snappy maps Android to its 32-bit ARM resource.
    boolean snappy = "snappy".equals(codec);
    String runtime = System.getProperty("java.runtime.name");
    if (snappy) System.setProperty("java.runtime.name", "OpenJDK Runtime Environment");
    try (URLClassLoader loader =
             new URLClassLoader(new URL[] {jar.toUri().toURL()}, Codecs.class.getClassLoader())) {
      if (!Arrays.equals(input, roundTrip(loader, codec, input)) || !Payload.mappedImage(image)) {
        throw new AssertionError("Original JNI image did not round-trip " + codec);
      }
      if (snappy && "aarch64".equals(System.getProperty("os.arch"))) {
        runSnappySignal(loader);
      }
      if (benchmark) {
        measureStreams(loader);
      } else if ("zstd".equals(codec)) {
        runZstdAddresses(loader);
        runConcurrentZstdStreams(loader);
        runBoundaryStreams(loader, false);
        runBoundaryStreams(loader, true);
      }
      return new WeakReference<>(loader);
    } finally {
      if (snappy) restoreProperty("java.runtime.name", runtime);
    }
  }

  private static void restoreProperty(String key, String saved) {
    if (saved == null) System.clearProperty(key);
    else System.setProperty(key, saved);
  }

  private static WeakReference<ClassLoader> invokeSqlite(
      Path jar, String image, Path installed) throws Exception {
    String runtime = System.getProperty("java.runtime.name");
    String path = System.getProperty("org.sqlite.lib.path");
    String name = System.getProperty("org.sqlite.lib.name");
    URL[] urls = {jar.resolveSibling("methods.jar").toUri().toURL(), jar.toUri().toURL()};
    try (URLClassLoader loader = new URLClassLoader(urls, Codecs.class.getClassLoader())) {
      if (installed == null) {
        // Let the original JAR select and extract its GNU resource.
        System.clearProperty("org.sqlite.lib.path");
        System.clearProperty("org.sqlite.lib.name");
        System.setProperty("java.runtime.name", "OpenJDK Runtime Environment");
      } else {
        // Point the driver at the packaged image with the runtime name untouched.
        System.setProperty("org.sqlite.lib.path", installed.toString());
        System.setProperty("org.sqlite.lib.name", image);
      }
      loader.loadClass("probe.borrowed.SqliteProbe").getMethod("verify").invoke(null);
      if (!Payload.mappedImage(image)) throw new AssertionError("Missing Guest SQLite");
      return new WeakReference<>(loader);
    } finally {
      restoreProperty("org.sqlite.lib.path", path);
      restoreProperty("org.sqlite.lib.name", name);
      if (installed == null) restoreProperty("java.runtime.name", runtime);
    }
  }

  private static void runSqlite(Path jar, Path installed) throws Exception {
    String image = "libtrial_sqlite.so";
    String runtime = System.getProperty("java.runtime.name");
    String path = System.getProperty("org.sqlite.lib.path");
    String name = System.getProperty("org.sqlite.lib.name");
    for (int cycle = 0; cycle < 2; ++cycle) {
      long previous = Payload.lastGuestHandle();
      WeakReference<ClassLoader> loader = invokeSqlite(jar, image, installed);
      awaitRetirement(loader, previous, image, false);
      if (!java.util.Objects.equals(runtime, System.getProperty("java.runtime.name"))
          || !java.util.Objects.equals(path, System.getProperty("org.sqlite.lib.path"))
          || !java.util.Objects.equals(name, System.getProperty("org.sqlite.lib.name"))) {
        throw new AssertionError("SQLite test changed process properties");
      }
    }
    System.out.println("SQLite reload passed source=" + (installed == null ? "jar" : "installed")
        + " runtime=" + runtime);
  }

  static void measureZstd(Path files) throws Exception {
    long previous = Payload.lastGuestHandle();
    String image = "libtrial_zstd.so";
    WeakReference<ClassLoader> loader = invoke(files.resolve("zstd.jar"), "zstd", image, true);
    awaitRetirement(loader, previous, image, false);
    System.out.println("Zstd benchmark image retired");
  }

  private static void measureStreams(ClassLoader loader) throws Exception {
    Constructor<?> output = loader.loadClass("com.github.luben.zstd.ZstdOutputStream")
        .getConstructor(OutputStream.class);
    Constructor<?> input =
        loader.loadClass("com.github.luben.zstd.ZstdInputStream").getConstructor(InputStream.class);
    long[] before = new long[3];
    long[] after = new long[3];
    System.out.println("ZSTD_TID," + Payload.hostTid());
    for (int chunk : new int[] {1, 8, 64, 4096}) {
      // Keep even the largest chunk above the sub-millisecond timer range.
      byte[] data = new byte[chunk == 4096 ? 8 * 1024 * 1024 : 256 * 1024];
      for (int i = 0; i < data.length; i++) data[i] = (byte) ((i / 15) ^ i);
      byte[] decoded = new byte[data.length];
      byte[] expected = null;
      for (int batch = -1; batch <= 7; batch++) {
        ByteArrayOutputStream target = new ByteArrayOutputStream(256 * 1024);
        OutputStream encoder = (OutputStream) output.newInstance(target);
        Payload.boundaryUsage(before);
        long start = System.nanoTime();
        try (OutputStream stream = encoder) {
          for (int off = 0; off < data.length; off += chunk) {
            stream.write(data, off, chunk);
          }
        }
        long wall = System.nanoTime() - start;
        Payload.boundaryUsage(after);
        byte[] packed = target.toByteArray();
        if (expected == null) expected = packed;
        if (!Arrays.equals(expected, packed)) {
          throw new AssertionError("Zstd output changed across batches");
        }
        CRC32 crc = new CRC32();
        crc.update(packed);
        if (batch > 0) {
          streamSample("write", chunk, batch, data.length, data.length / chunk, wall,
              before, after, packed.length, crc.getValue());
        }

        Arrays.fill(decoded, (byte) 0x6d);
        InputStream decoder = (InputStream) input.newInstance(new ByteArrayInputStream(packed));
        int reads = 0;
        Payload.boundaryUsage(before);
        start = System.nanoTime();
        try (InputStream stream = decoder) {
          for (int off = 0; off < data.length; reads++) {
            int n = stream.read(decoded, off, Math.min(chunk, data.length - off));
            if (n <= 0) throw new AssertionError("Incomplete Zstd stream at " + off);
            off += n;
          }
          if (stream.read() != -1) throw new AssertionError("Trailing Zstd output");
        }
        wall = System.nanoTime() - start;
        Payload.boundaryUsage(after);
        if (!Arrays.equals(data, decoded)) throw new AssertionError("Zstd decoded bytes changed");
        if (batch > 0) {
          streamSample("read", chunk, batch, data.length, reads, wall,
              before, after, packed.length, crc.getValue());
        }
      }
    }
  }

  private static void streamSample(String action, int chunk, int batch, int bytes, int calls,
      long wall, long[] before, long[] after, int packed, long crc) {
    System.out.println("ZSTD_STREAM," + action + "," + chunk + "," + batch + "," + bytes
        + "," + calls + "," + wall + "," + (after[0] - before[0]) + ","
        + (after[1] - before[1]) + "," + (after[2] - before[2]) + "," + packed + "," + crc);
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
    System.out.printf("Zstd direct addresses input=0x%016x packed=0x%016x output=0x%016x%n",
        inputAddress, packedAddress, outputAddress);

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

  private static void runConcurrentZstdStreams(ClassLoader loader) throws Exception {
    Constructor<?> output = loader.loadClass("com.github.luben.zstd.ZstdOutputStream")
                                .getConstructor(OutputStream.class);
    Constructor<?> input =
        loader.loadClass("com.github.luben.zstd.ZstdInputStream").getConstructor(InputStream.class);
    // Keep more carriers live than fit in either initial table, as independent
    // Distant Horizons tasks do across stream creation, IO and close.
    int count = 20;
    CyclicBarrier live = new CyclicBarrier(count);
    AtomicReference<Throwable> failure = new AtomicReference<>();
    Thread[] threads = new Thread[count];
    for (int i = 0; i < count; i++) {
      final int seed = i;
      threads[i] = new Thread(() -> {
        byte[] expected = new byte[128 * 1024 + seed];
        new Random(seed).nextBytes(expected);
        try {
          for (int round = 0; round < 4; round++) {
            ByteArrayOutputStream compressed = new ByteArrayOutputStream();
            try (OutputStream stream = (OutputStream) output.newInstance(compressed)) {
              live.await(15, TimeUnit.SECONDS);
              stream.write(expected);
            }

            ByteArrayInputStream encoded = new ByteArrayInputStream(compressed.toByteArray());
            try (InputStream stream = (InputStream) input.newInstance(encoded)) {
              byte[] decoded = new byte[expected.length];
              int offset = 0;
              while (offset < decoded.length) {
                int read = stream.read(decoded, offset, decoded.length - offset);
                if (read <= 0) {
                  throw new AssertionError("Incomplete Zstd decode");
                }
                offset += read;
              }
              if (stream.read() != -1 || !Arrays.equals(expected, decoded)) {
                throw new AssertionError("Concurrent Zstd bytes changed");
              }
            }
          }
        } catch (Throwable error) {
          failure.compareAndSet(null, error);
        } finally {
          try {
            Payload.retireWhenIdle();
          } catch (Throwable error) {
            failure.compareAndSet(null, error);
          }
        }
      }, "sdk-zstd-stream-" + i);
      threads[i].start();
    }
    for (Thread thread : threads) {
      thread.join();
    }
    if (failure.get() != null) {
      throw new AssertionError("Concurrent Zstd stream round-trip failed", failure.get());
    }
    System.out.println("Concurrent Zstd streams passed carriers=" + count);
  }

  private static final int[] ZSTD_LENGTHS = {0, 0x3fff, 0x4000, 0x4001, 0x1000f, 0x10010, 0x10011};
  private static final int[] ZSTD_OFFSETS = {0, 1, 17};

  private static void runBoundaryStreams(ClassLoader loader, boolean direct) throws Exception {
    final int count = 12;
    CyclicBarrier start = new CyclicBarrier(count);
    AtomicReference<Throwable> failure = new AtomicReference<>();
    Thread[] workers = new Thread[count];
    for (int i = 0; i < count; i++) {
      final int worker = i;
      workers[i] = new Thread(() -> {
        try {
          start.await(30, TimeUnit.SECONDS);
          for (int length : ZSTD_LENGTHS) {
            for (int offset : ZSTD_OFFSETS) {
              byte[] source = new byte[length + offset + 19];
              new Random(0x5a17L + worker * 1009L + length * 31L + offset).nextBytes(source);
              byte[] expected = Arrays.copyOfRange(source, offset, offset + length);
              if (direct) {
                directBoundaryRoundTrip(loader, expected, offset);
              } else {
                arrayBoundaryRoundTrip(loader, source, offset, expected);
              }
            }
          }
        } catch (Throwable error) {
          failure.compareAndSet(
              null, new AssertionError("worker=" + worker + " direct=" + direct, error));
        } finally {
          try {
            Payload.retireWhenIdle();
          } catch (Throwable error) {
            failure.compareAndSet(null, error);
          }
        }
      }, "sdk-zstd-boundary-" + (direct ? "direct-" : "array-") + i);
      workers[i].start();
    }
    for (Thread worker : workers) {
      worker.join();
    }
    if (failure.get() != null) {
      throw new AssertionError("Zstd boundary stream round-trip failed", failure.get());
    }
    System.out.println("Zstd boundary streams passed direct=" + direct + " carriers=" + count);
  }

  private static void arrayBoundaryRoundTrip(
      ClassLoader loader, byte[] source, int offset, byte[] expected) throws Exception {
    ByteArrayOutputStream encoded = new ByteArrayOutputStream();
    try (OutputStream stream =
             (OutputStream) loader.loadClass("com.github.luben.zstd.ZstdOutputStream")
                 .getConstructor(OutputStream.class)
                 .newInstance(encoded)) {
      stream.write(source, offset, expected.length);
      stream.flush();
    }
    byte[] decoded = new byte[expected.length + offset + 19];
    Arrays.fill(decoded, (byte) 0x6d);
    try (
        InputStream stream = (InputStream) loader.loadClass("com.github.luben.zstd.ZstdInputStream")
            .getConstructor(InputStream.class)
            .newInstance(new ByteArrayInputStream(encoded.toByteArray()))) {
      int pos = 0;
      while (pos < expected.length) {
        int n = stream.read(decoded, offset + pos, Math.min(0x4000, expected.length - pos));
        if (n <= 0)
          throw new AssertionError("Incomplete decode at " + pos);
        pos += n;
      }
      if (stream.read() != -1)
        throw new AssertionError("Unexpected trailing output");
    }
    if (!Arrays.equals(expected, Arrays.copyOfRange(decoded, offset, offset + expected.length))) {
      throw new AssertionError(
          "Array data changed length=" + expected.length + " offset=" + offset);
    }
    for (int i = 0; i < decoded.length; i++) {
      if ((i < offset || i >= offset + expected.length) && decoded[i] != (byte) 0x6d) {
        throw new AssertionError("Array guard changed at " + i);
      }
    }
  }

  private static final class AuditDirect implements AutoCloseable {
    final long handle;
    final ByteBuffer parent;
    final ByteBuffer view;

    AuditDirect(int length, int offset) {
      int capacity = length + offset + 32;
      handle = Payload.pointerAuditEnabled() ? Payload.pointerAuditAlloc(capacity) : 0;
      ByteBuffer allocated = null;
      try {
        allocated =
            handle != 0 ? Payload.pointerAuditBuffer(handle) : ByteBuffer.allocateDirect(capacity);
        if (allocated == null)
          throw new OutOfMemoryError("direct audit buffer");
        for (int i = 0; i < allocated.capacity(); i++) allocated.put(i, (byte) 0x6d);
        allocated.position(8).limit(allocated.capacity() - 8);
        view = allocated.slice();
        parent = allocated;
      } catch (Throwable t) {
        if (handle != 0)
          Payload.pointerAuditFree(handle, allocated);
        throw t;
      }
    }

    void check(int offset, int length, boolean before) {
      if (handle != 0)
        Payload.pointerAuditCheck(handle, view, offset, length, before);
    }

    @Override
    public void close() {
      if (handle != 0)
        Payload.pointerAuditFree(handle, parent);
    }
  }

  private static void checkDirectGuards(ByteBuffer buffer, int offset, int length) {
    ByteBuffer whole = buffer.duplicate();
    whole.clear();
    for (int i = 0; i < whole.capacity(); i++) {
      if ((i < offset || i >= offset + length) && whole.get(i) != (byte) 0x6d) {
        throw new AssertionError(
            "Direct guard changed at " + i + " offset=" + offset + " length=" + length);
      }
    }
  }

  private static void directBoundaryRoundTrip(ClassLoader loader, byte[] expected, int offset)
      throws Exception {
    Class<?> comp = loader.loadClass("com.github.luben.zstd.ZstdCompressCtx");
    Class<?> decomp = loader.loadClass("com.github.luben.zstd.ZstdDecompressCtx");
    Class<?> directive = loader.loadClass("com.github.luben.zstd.EndDirective");
    Object end = directive.getField("END").get(null);
    long bound = (Long) loader.loadClass("com.github.luben.zstd.Zstd")
                     .getMethod("compressBound", long.class)
                     .invoke(null, (long) expected.length);
    try (AuditDirect sourceAlloc = new AuditDirect(expected.length, offset);
        AuditDirect packedAlloc = new AuditDirect((int) bound, offset);
        AuditDirect decodedAlloc = new AuditDirect(expected.length, offset)) {
      ByteBuffer source = sourceAlloc.view;
      source.position(offset);
      source.put(expected);
      source.position(offset).limit(offset + expected.length);
      ByteBuffer packed = packedAlloc.view;
      packed.position(offset).limit(offset + (int) bound);
      Object c = comp.getConstructor().newInstance();
      try {
        Method compress = comp.getMethod(
            "compressDirectByteBufferStream", ByteBuffer.class, ByteBuffer.class, directive);
        boolean done;
        do {
          int in = source.position(), out = packed.position();
          int inLength = source.remaining(), outLength = packed.remaining();
          sourceAlloc.check(in, inLength, true);
          packedAlloc.check(out, outLength, true);
          try {
            done = (Boolean) compress.invoke(c, packed, source, end);
          } finally {
            packedAlloc.check(out, outLength, false);
            sourceAlloc.check(in, inLength, false);
          }
          checkDirectGuards(source, offset, expected.length);
          checkDirectGuards(packed, offset, (int) bound);
          if (!done && source.position() == in && packed.position() == out) {
            throw new AssertionError("Compression made no progress");
          }
          if (!done && !packed.hasRemaining())
            throw new AssertionError("Compressed buffer exhausted");
        } while (!done);
      } finally {
        ((AutoCloseable) c).close();
      }
      if (source.hasRemaining())
        throw new AssertionError("Compression left input");
      int endPos = packed.position();
      packed.limit(endPos).position(offset);
      ByteBuffer decoded = decodedAlloc.view;
      decoded.position(offset).limit(offset + expected.length);
      Object d = decomp.getConstructor().newInstance();
      try {
        Method decompress = decomp.getMethod(
            "decompressDirectByteBufferStream", ByteBuffer.class, ByteBuffer.class);
        boolean done;
        do {
          int in = packed.position(), out = decoded.position();
          int inLength = packed.remaining(), outLength = decoded.remaining();
          packedAlloc.check(in, inLength, true);
          decodedAlloc.check(out, outLength, true);
          try {
            done = (Boolean) decompress.invoke(d, decoded, packed);
          } finally {
            decodedAlloc.check(out, outLength, false);
            packedAlloc.check(in, inLength, false);
          }
          checkDirectGuards(packed, offset, (int) bound);
          checkDirectGuards(decoded, offset, expected.length);
          if (!done && packed.position() == in && decoded.position() == out) {
            throw new AssertionError("Decompression made no progress");
          }
          if (!done && (!packed.hasRemaining() || !decoded.hasRemaining())) {
            throw new AssertionError("Incomplete direct stream");
          }
        } while (!done);
      } finally {
        ((AutoCloseable) d).close();
      }
      if (packed.hasRemaining() || decoded.position() != offset + expected.length) {
        throw new AssertionError("Direct stream lengths changed");
      }
      for (int i = 0; i < expected.length; i++) {
        if (decoded.get(offset + i) != expected[i]) {
          throw new AssertionError("Direct data changed length=" + expected.length
              + " offset=" + offset + " index=" + i);
        }
      }
    }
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
    ByteBuffer reference = ByteBuffer.allocateDirect(1 + baseline);
    encoded.position(1).limit(1 + baseline);
    reference.position(1);
    reference.put(encoded);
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
        if (length != baseline || !Payload.snappyMatches(reference, encoded, length)) {
          throw new AssertionError("Snappy compressed bytes changed under signal delivery");
        }
        int output = (Integer) decompress.invoke(codec, encoded, 1, length, decoded, 1);
        decoded.position(1).limit(1 + output);
        if (output != size || !Payload.snappyMatches(input, decoded, output)) {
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

  private static void awaitRetirement(WeakReference<ClassLoader> loader, long previous,
      String image, boolean staysMapped) throws Exception {
    long handle = Payload.lastGuestHandle();
    if (handle == 0 || handle == previous) {
      throw new AssertionError("Original JNI image did not open a new Guest handle " + image);
    }
    long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(15);
    while (loader.get() != null || !Payload.retiredGuestHandle(handle)
        || Payload.mappedImage(image) != staysMapped) {
      if (System.nanoTime() >= deadline) {
        throw new AssertionError("Original JNI image did not complete retirement " + image);
      }
      System.gc();
      Thread.sleep(20);
    }
    Payload.retireWhenIdle();
  }

  static void run(Path files, Path installed) throws Exception {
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
        WeakReference<ClassLoader> loader = invoke(jar, codec, image, false);
        awaitRetirement(loader, lastHandle, image, staysMapped);
      }
      System.out.println(
          "Original JNI round-trip and reload passed " + codec + ", resident=" + staysMapped);
    }
    Path sqlite = files.resolve("sqlite.jar");
    if (Files.isRegularFile(sqlite)) {
      runSqlite(sqlite, installed);
      runSqlite(sqlite, null);
      System.out.println("Original JNI round-trip and reload passed sqlite, resident=false");
    }
  }
}
