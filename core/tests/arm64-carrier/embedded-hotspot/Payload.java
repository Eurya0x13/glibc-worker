package probe;

import java.nio.ByteBuffer;

public final class Payload {
  private static volatile long firstHash;

  private static final long STREAM_EXPECTED = 0xdfbf8c98fd3fd3d0L;
  private static final long[] streamEvidence = new long[4];

  private static native long XXH64_init(long seed);
  private static native void XXH64_update(long state, byte[] data, int offset, int length);
  private static native long XXH64_digest(long state);
  private static native void XXH64_free(long state);
  private static native void checkpoint(int index);
  private static native int witness(int value);
  private static native long hash(ByteBuffer buffer, int offset, int length, long seed);

  private static long streamHash() {
    final long seed = 0x0123456789abcdefL;
    byte[] data = new byte[103];
    java.util.Arrays.fill(data, (byte) 0x5a);
    for (int i = 0; i < 97; ++i) {
      data[i + 3] = (byte) (17 * i + 3);
    }
    ByteBuffer direct = ByteBuffer.allocateDirect(data.length);
    direct.put(data);
    checkpoint(1);
    streamEvidence[0] = hash(direct, 3, 97, seed);

    checkpoint(2);
    long state = XXH64_init(seed);
    checkpoint(3);
    if (state == 0) {
      throw new AssertionError("GNU stream init");
    }
    try {
      XXH64_update(state, data, 3, 37);
      ++streamEvidence[2];
      checkpoint(4);
      XXH64_update(state, data, 40, 60);
      ++streamEvidence[2];
      checkpoint(5);
      streamEvidence[1] = XXH64_digest(state);
      checkpoint(6);
    } finally {
      XXH64_free(state);
      ++streamEvidence[3];
      checkpoint(7);
    }
    if (streamEvidence[0] != STREAM_EXPECTED || streamEvidence[1] != streamEvidence[0]) {
      throw new AssertionError("GNU streaming / one-shot hash mismatch");
    }
    return streamEvidence[1];
  }

  public static long run(boolean guest, boolean stream) {
    if (!System.getProperty("java.vm.name").contains("HotSpot")
        && !System.getProperty("java.vm.name").contains("OpenJDK")) {
      throw new AssertionError("Unexpected VM name: " + System.getProperty("java.vm.name"));
    }
    if (witness(41) != 42) {
      throw new AssertionError("Native callback");
    }
    if (!guest) {
      return 42;
    }
    ByteBuffer buffer = ByteBuffer.allocateDirect(5);
    buffer.put(new byte[] {0, 97, 98, 99, 0});
    long value = hash(buffer, 1, 3, 0);
    if (value != 0x44bc2cf5ad770999L) {
      throw new AssertionError("XXH64: " + Long.toHexString(value));
    }
    firstHash = stream ? streamHash() : value;
    return firstHash;
  }

  public static int echoMarker(int challenge) {
    return challenge + 1;
  }

  public static int reuse(int challenge) {
    if (firstHash != 0x44bc2cf5ad770999L && firstHash != STREAM_EXPECTED) {
      throw new AssertionError("First JNI result was not retained");
    }
    return (challenge ^ (int) firstHash) & Integer.MAX_VALUE;
  }
}
