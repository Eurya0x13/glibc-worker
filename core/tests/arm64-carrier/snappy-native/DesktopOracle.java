import java.io.IOException;
import java.lang.ref.Reference;
import java.nio.ByteBuffer;
import java.nio.file.Path;
import org.xerial.snappy.SnappyNative;

public class DesktopOracle {
  private static native long address(ByteBuffer buffer);

  private static void require(boolean condition) {
    if (!condition) {
      throw new AssertionError();
    }
  }

  public static void main(String[] args) throws Exception {
    Path dir = Path.of(args[0]);
    System.load(dir.resolve("libsnappyjava.so").toString());
    System.load(dir.resolve("libaddress.so").toString());

    SnappyNative codec = new SnappyNative();
    ByteBuffer source = ByteBuffer.allocateDirect(7);
    source.put(new byte[] {99, 7, 0, 'a', 22, 1, 0});
    ByteBuffer output = ByteBuffer.allocateDirect(9);
    output.put(0, (byte) 44);
    output.put(8, (byte) 55);
    long input = address(source), dest = address(output);

    require(codec.isValidCompressedBuffer(input, 1, 6));
    require(codec.uncompressedLength(input + 1, 6) == 7);
    require(codec.rawUncompress(input + 1, 6, dest + 1) == 7);
    for (int i = 1; i <= 7; i++) {
      require(output.get(i) == 'a');
    }
    require(output.get(0) == 44 && output.get(8) == 55);

    require(!codec.isValidCompressedBuffer(input, 1, 5));
    require(codec.uncompressedLength(input + 1, 5) == 7);
    try {
      codec.rawUncompress(input + 1, 5, dest + 1);
      throw new AssertionError("expected IOException");
    } catch (IOException expected) {
      System.out.println("desktop_snappy decoded=7 truncated=false exception=IOException");
    }
    Reference.reachabilityFence(source);
    Reference.reachabilityFence(output);
  }
}
