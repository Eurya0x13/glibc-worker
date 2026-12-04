package probe.snappy;

import java.lang.invoke.MethodHandles;
import java.lang.invoke.VarHandle;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

final class SignalWindow {
  private static final VarHandle PHASE =
      MethodHandles.byteBufferViewVarHandle(int[].class, ByteOrder.nativeOrder());

  static long run(ByteBuffer control, int iterations, long value) {
    if (!PHASE.compareAndSet(control, 0, 0, 1)) {
      throw new IllegalStateException("Signal window could not arm");
    }
    for (int i = 0; i < iterations; ++i) {
      value = (value ^ (value >>> 23)) * 0x2545f4914f6cdd1dL + i;
    }
    return value;
  }
}
