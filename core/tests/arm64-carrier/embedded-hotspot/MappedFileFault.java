package probe;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.MappedByteBuffer;
import java.nio.channels.FileChannel;

/** HotSpot regression for a file mapping that loses its backing page. */
public final class MappedFileFault {
  private MappedFileFault() {}

  private static MappedByteBuffer mapByte(RandomAccessFile file, int value) throws IOException {
    file.seek(0);
    file.writeByte(value);
    return file.getChannel().map(FileChannel.MapMode.READ_ONLY, 0, 1);
  }

  private static File backingFile() throws IOException {
    // The Android fixture places the first classpath entry in its private app directory.
    String payloadPath = System.getProperty("java.class.path").split(File.pathSeparator, 2)[0];
    File payload = new File(payloadPath).getAbsoluteFile();
    return File.createTempFile("gw-mapped-", ".bin", payload.getParentFile());
  }

  private static void remove(File backing) throws IOException {
    if (!backing.delete()) {
      throw new IOException("Could not remove " + backing);
    }
  }

  public static int prime() throws IOException {
    File backing = backingFile();
    try (RandomAccessFile file = new RandomAccessFile(backing, "rw")) {
      return mapByte(file, 0x5a).get(0);
    } finally {
      remove(backing);
    }
  }

  public static String check() throws IOException {
    File backing = backingFile();
    try (RandomAccessFile file = new RandomAccessFile(backing, "rw")) {
      MappedByteBuffer mapping = mapByte(file, 0x5a);
      int before = mapping.get(0);
      file.getChannel().truncate(0);
      long truncated = file.length();
      if (before != 0x5a || truncated != 0) {
        throw new AssertionError("Mapping or truncation control failed");
      }

      // HotSpot can report an unsafe-access fault at the next VM transition.
      // https://github.com/openjdk/jdk17u/blob/master/src/hotspot/os_cpu/linux_x86/os_linux_x86.cpp
      String caught;
      try {
        int value = mapping.get(0);
        Thread.yield();
        throw new AssertionError("Truncated mapping returned " + value);
      } catch (InternalError fault) {
        caught = fault.getClass().getName();
      }

      int after = mapByte(file, 0x6b).get(0);
      if (after != 0x6b) {
        throw new AssertionError("Fresh mapping failed after recovery");
      }
      return "mapped-before=" + before + " truncated=" + truncated + " caught=" + caught
          + " mapped-after=" + after;
    } finally {
      remove(backing);
    }
  }

  public static void main(String[] args) throws IOException {
    System.out.println(check());
  }
}
