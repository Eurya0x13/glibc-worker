package probe.snappy;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.Arrays;
import org.xerial.snappy.Snappy;
import org.xerial.snappy.SnappyError;
import org.xerial.snappy.SnappyErrorCode;
import org.xerial.snappy.SnappyNative;

public final class Overloads {
  private static final byte GUARD = (byte) 0xa5;
  private static final byte[] TEXT = {'S', 'n', 'a', 'p', 'p', 'y', '!'};
  // Original Snappy block format: varint size, seven-byte literal tag, literal.
  private static final byte[] BLOCK = {7, 24, 'S', 'n', 'a', 'p', 'p', 'y', '!'};
  private static final int INPUT = 2, PACKED = 3, OUTPUT = 4;
  // Snappy's MaxCompressedLength reserves 32 + n + floor(n/6) bytes.
  private static final int ENCODE_SPACE = 32 + TEXT.length + TEXT.length / 6;

  private static void require(boolean ok, String what) {
    if (!ok) {
      throw new AssertionError(what);
    }
  }

  private static void expectBytes(ByteBuffer storage, int offset, byte[] bytes) {
    for (int i = 0; i < bytes.length; ++i) {
      require(storage.get(offset + i) == bytes[i], "unexpected byte at " + (offset + i));
    }
  }

  private static void guards(ByteBuffer storage, int start, int end) {
    ByteBuffer all = storage.duplicate();
    all.clear();
    for (int i = 0; i < all.capacity(); ++i) {
      if (i < start || i >= end) {
        require(all.get(i) == GUARD, "overwrote guard at " + i);
      }
    }
  }

  private static void decoded(ByteBuffer storage, byte last) {
    byte[] wanted = TEXT.clone();
    wanted[wanted.length - 1] = last;
    expectBytes(storage, OUTPUT, wanted);
    guards(storage, OUTPUT, OUTPUT + wanted.length);
  }

  private static void checkException(IOException error) {
    require(error.getClass() == IOException.class, "original Snappy IOException");
    require("FAILED_TO_UNCOMPRESS(5)".equals(error.getMessage()), "Snappy error code");
    boolean callback = false, decoder = false;
    for (StackTraceElement frame : error.getStackTrace()) {
      if (frame.getClassName().equals(SnappyNative.class.getName())) {
        callback |= frame.getMethodName().equals("throw_error");
        decoder |= frame.getMethodName().equals("rawUncompress") && frame.isNativeMethod();
      }
    }
    require(callback && decoder, "original native decoder and Java exception callback");
  }

  private static void largeRoundTrips(int length) throws IOException {
    SnappyNative codec = new SnappyNative();
    byte[] input = new byte[INPUT + length];
    for (int i = 0; i < length; ++i) {
      input[INPUT + i] = (byte) (i + 7);
    }

    int max = 32 + length + length / 6;
    byte[] packed = new byte[PACKED + max + 2], output = new byte[OUTPUT + length + 2];
    Arrays.fill(packed, GUARD);
    Arrays.fill(output, GUARD);
    int encoded = codec.rawCompress(input, INPUT, length, packed, PACKED);
    require(encoded > 0 && encoded <= max, "large heap compression");
    require(codec.rawUncompress(packed, PACKED, encoded, output, OUTPUT) == length,
        "large heap decompression");
    guards(ByteBuffer.wrap(packed), PACKED, PACKED + max);
    guards(ByteBuffer.wrap(output), OUTPUT, OUTPUT + length);

    ByteBuffer source = directBuffer(input.length), compressed = directBuffer(packed.length),
               decoded = directBuffer(output.length);
    source.put(input).clear();
    int compressedSize = codec.rawCompress(source, INPUT, length, compressed, PACKED);
    require(compressedSize == encoded, "array and direct compressed length");
    require(codec.rawUncompress(compressed, PACKED, compressedSize, decoded, OUTPUT) == length,
        "large direct decompression");
    guards(compressed, PACKED, PACKED + max);
    guards(decoded, OUTPUT, OUTPUT + length);
    for (int i = 0; i < length; ++i) {
      byte want = (byte) (i + 7);
      require(input[INPUT + i] == want && source.get(INPUT + i) == want
              && output[OUTPUT + i] == want && decoded.get(OUTPUT + i) == want,
          "large round trip bytes");
    }
    for (int i = 0; i < encoded; ++i) {
      require(packed[PACKED + i] == compressed.get(PACKED + i), "identical compressed data");
    }
  }

  private static void heap() throws IOException {
    byte[] input = new byte[12], packed = new byte[64], out = new byte[16];
    Arrays.fill(input, GUARD);
    Arrays.fill(packed, GUARD);
    Arrays.fill(out, GUARD);
    System.arraycopy(TEXT, 0, input, INPUT, TEXT.length);
    int n = Snappy.compress(input, INPUT, TEXT.length, packed, PACKED);
    require(n == BLOCK.length, "heap encoded length");
    expectBytes(ByteBuffer.wrap(packed), PACKED, BLOCK);
    // The compressor may use its maximum output workspace beyond the returned length.
    guards(ByteBuffer.wrap(packed), PACKED, PACKED + ENCODE_SPACE);
    guards(ByteBuffer.wrap(input), INPUT, INPUT + TEXT.length);
    expectBytes(ByteBuffer.wrap(input), INPUT, TEXT);

    require(Snappy.isValidCompressedBuffer(packed, PACKED, n), "heap block validity");
    require(Snappy.uncompressedLength(packed, PACKED, n) == TEXT.length, "heap length");
    require(Snappy.uncompress(packed, PACKED, n, out, OUTPUT) == TEXT.length, "heap decode");
    decoded(ByteBuffer.wrap(out), (byte) '!');
    require(!Snappy.isValidCompressedBuffer(packed, PACKED, n - 1), "heap truncated validity");
    try {
      Snappy.uncompress(packed, PACKED, n - 1, out, OUTPUT);
      throw new AssertionError("truncated heap block decoded");
    } catch (IOException failure) {
      checkException(failure);
    }
    guards(ByteBuffer.wrap(out), OUTPUT, OUTPUT + TEXT.length);

    try {
      Snappy.isValidCompressedBuffer(packed, -1, n);
      throw new AssertionError("negative array offset accepted");
    } catch (IllegalArgumentException range) {
      require(range.getClass() == IllegalArgumentException.class, "heap range check");
    }
    packed[PACKED + n - 1] = '?';
    require(Snappy.uncompress(packed, PACKED, n, out, OUTPUT) == TEXT.length, "heap recovery");
    decoded(ByteBuffer.wrap(out), (byte) '?');
  }

  private static ByteBuffer directBuffer(int size) {
    ByteBuffer buffer = ByteBuffer.allocateDirect(size);
    for (int i = 0; i < size; ++i) {
      buffer.put(i, GUARD);
    }
    return buffer;
  }

  private static void window(ByteBuffer buffer, int pos, int limit) {
    require(buffer.position() == pos && buffer.limit() == limit, "direct buffer window");
  }

  private static void direct() throws IOException {
    ByteBuffer input = directBuffer(12), packed = directBuffer(64), out = directBuffer(16);
    input.position(INPUT);
    input.put(TEXT).limit(INPUT + TEXT.length).position(INPUT);
    packed.position(PACKED).limit(PACKED + 1);
    int n = Snappy.compress(input, packed);
    require(n == BLOCK.length, "direct encoded length");
    window(input, INPUT, INPUT + TEXT.length);
    window(packed, PACKED, PACKED + n);
    expectBytes(packed, PACKED, BLOCK);
    guards(packed, PACKED, PACKED + ENCODE_SPACE);
    guards(input, INPUT, INPUT + TEXT.length);
    expectBytes(input, INPUT, TEXT);

    require(Snappy.isValidCompressedBuffer(packed), "direct block validity");
    require(Snappy.uncompressedLength(packed) == TEXT.length, "direct length");
    out.position(OUTPUT);
    require(Snappy.uncompress(packed, out) == TEXT.length, "direct decode");
    window(packed, PACKED, PACKED + n);
    window(out, OUTPUT, OUTPUT + TEXT.length);
    decoded(out, (byte) '!');

    packed.limit(PACKED + n - 1);
    out.limit(out.capacity());
    require(!Snappy.isValidCompressedBuffer(packed), "direct truncated validity");
    try {
      Snappy.uncompress(packed, out);
      throw new AssertionError("truncated direct block decoded");
    } catch (IOException failure) {
      checkException(failure);
    }
    window(packed, PACKED, PACKED + n - 1);
    window(out, OUTPUT, out.capacity());
    guards(out, OUTPUT, OUTPUT + TEXT.length);

    try {
      Snappy.compress(ByteBuffer.allocate(1), packed);
      throw new AssertionError("heap ByteBuffer accepted by direct compressor");
    } catch (SnappyError type) {
      require(type.errorCode == SnappyErrorCode.NOT_A_DIRECT_BUFFER, "direct buffer type check");
    }
    packed.limit(PACKED + n);
    packed.put(PACKED + n - 1, (byte) '?');
    require(Snappy.uncompress(packed, out) == TEXT.length, "direct recovery");
    window(out, OUTPUT, OUTPUT + TEXT.length);
    window(packed, PACKED, PACKED + n);
    decoded(out, (byte) '?');
  }

  public static String run() throws IOException {
    heap();
    direct();
    largeRoundTrips(257);
    largeRoundTrips(1024 * 1024);
    return "heap=7/7 direct=7/7 overload_exceptions=2 roundtrips=257/1048576";
  }
}
