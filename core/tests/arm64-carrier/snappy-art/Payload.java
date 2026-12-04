package dev.glibcworker.snappy;

import java.io.IOException;
import java.lang.ref.Reference;
import java.nio.ByteBuffer;
import org.xerial.snappy.SnappyNative;

public final class Payload {
  private static native long address(ByteBuffer buffer);
  private static native int checkpoint(int step);

  private static void require(boolean value, String what) {
    if (!value) {
      throw new AssertionError(what);
    }
  }

  private static void checked(boolean guarded, int step) {
    if (guarded) {
      int rc = checkpoint(step);
      require(rc == 0, "GNU/Host TLS checkpoint " + step + " status " + rc);
    }
  }

  private static void decode(SnappyNative codec, ByteBuffer output, long src, long dst, byte want)
      throws IOException {
    require(codec.isValidCompressedBuffer(src, 1, 6), "valid");
    require(codec.uncompressedLength(src + 1, 6) == 7, "length");
    require(codec.rawUncompress(src + 1, 6, dst + 1) == 7, "decoded length");
    for (int i = 1; i <= 7; i++) {
      require(output.get(i) == want, "decoded byte " + i);
    }
    require(output.get(0) == 44 && output.get(8) == 55, "bounds");
  }

  static String run(boolean guarded) throws Exception {
    SnappyNative codec = new SnappyNative();
    ByteBuffer source = ByteBuffer.allocateDirect(7);
    source.put(new byte[] {99, 7, 0, 'a', 22, 1, 0});
    ByteBuffer output = ByteBuffer.allocateDirect(9);
    output.put(0, (byte) 44);
    output.put(8, (byte) 55);
    long src = address(source), dst = address(output);
    long carrier = Thread.currentThread().getId();

    checked(guarded, 0);
    decode(codec, output, src, dst, (byte) 'a');
    require(!codec.isValidCompressedBuffer(src, 1, 5), "truncated validator");
    checked(guarded, 1);
    try {
      codec.rawUncompress(src + 1, 5, dst + 1);
      throw new AssertionError("truncated decode succeeded");
    } catch (IOException failure) {
      require(failure.getClass() == IOException.class, "exception class");
      require("FAILED_TO_UNCOMPRESS(5)".equals(failure.getMessage()), "Snappy error code");
      boolean callback = false, nativeFrame = false;
      for (StackTraceElement frame : failure.getStackTrace()) {
        if (SnappyNative.class.getName().equals(frame.getClassName())) {
          callback |= "throw_error".equals(frame.getMethodName());
          nativeFrame |= "rawUncompress".equals(frame.getMethodName()) && frame.isNativeMethod();
        }
      }
      require(callback && nativeFrame, "original JNI and Java callback frames");
      require(carrier == Thread.currentThread().getId(), "exception carrier");
    }

    checked(guarded, 2);
    source.put(3, (byte) 'b');
    decode(codec, output, src, dst, (byte) 'b');
    checked(guarded, 3);
    Reference.reachabilityFence(source);
    Reference.reachabilityFence(output);
    return "decoded=7 exception=java.io.IOException error=FAILED_TO_UNCOMPRESS(5) "
        + "callback=SnappyNative.throw_error retry=7";
  }

  public static void main(String[] args) throws Exception {
    System.load(args[0]);
    System.load(args[1]);
    System.out.println("desktop " + run(false));
  }
}
