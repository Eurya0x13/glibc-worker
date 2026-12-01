import com.github.luben.zstd.Zstd;
import java.util.Arrays;

/** Measure the public allocating zstd-jni API with the same loop in every phase. */
public final class ZstdRoundtrip {
  private static void batch(byte[] input, int calls) {
    for (int i = 0; i < calls; ++i) {
      input[0] = (byte) i;
      byte[] encoded = Zstd.compress(input, 1);
      if (!Arrays.equals(input, Zstd.decompress(encoded, input.length))) {
        throw new AssertionError("zstd round trip changed input bytes");
      }
    }
  }

  public static void run() {
    byte[] input = new byte[4096];
    for (int i = 0; i < input.length; ++i) {
      input[i] = (byte) ((i * i) >>> 4);
    }

    // Keep the original 100 + 400 startup control. Warm and measure the same
    // method so crossing a compilation threshold in another loop cannot hide it.
    int[] calls = {100, 400, 4096, 4096, 4096, 4096, 4096, 4096, 4096};
    long[] start = new long[calls.length];
    long[] end = new long[calls.length];
    for (int i = 0; i < calls.length; ++i) {
      start[i] = System.nanoTime();
      batch(input, calls[i]);
      end[i] = System.nanoTime();
    }

    // Printing after all windows avoids timing output and its first-use JIT.
    for (int i = 0; i < calls.length; ++i) {
      System.out.println("ZSTD_ROUNDTRIP [" + calls[i] + "," + start[i] + "," + end[i] + "]");
    }
  }
}
