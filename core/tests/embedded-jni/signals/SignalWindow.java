package probe.snappy;

import java.nio.ByteBuffer;

final class SignalWindow {
  static long run(ByteBuffer control, int iterations, long value) {
    // Publish phase 1 to the native signal sender with an off-heap CAS.
    if (!Payload.MEMORY.compareAndSwapInt(null, Payload.address(control), 0, 1)) {
      throw new IllegalStateException("Signal window could not arm");
    }
    for (int i = 0; i < iterations; ++i) {
      value = (value ^ (value >>> 23)) * 0x2545f4914f6cdd1dL + i;
    }
    return value;
  }
}
