package dev.bamboo.game;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;

public final class GlibcWorker {
  private GlibcWorker() {}

  private static native int initialize(String lib, String java, String aliases, String temp);
  public static native String evidence();
  public static native int attachSignals();
  public static native int probeSignals();
  public static native int retireCarrier();
  public static native int closeProbe();
  public static native int closeState();
  public static native boolean unloaded();

  static void startGame() throws IOException {
    Path lib = Path.of(System.getProperty("java.library.path"));
    Path java = Path.of(System.getProperty("java.home"), "lib");
    Path temp = Path.of(System.getProperty("java.io.tmpdir")).toRealPath();
    Path aliases = Files.createTempDirectory(temp, "guest-");
    Files.createSymbolicLink(aliases.resolve("libc.so.6"), lib.resolve("libtrial_libc.so"));
    Files.createSymbolicLink(aliases.resolve("libm.so.6"), lib.resolve("libtrial_m.so"));
    Files.createSymbolicLink(aliases.resolve("libgcc_s.so.1"), lib.resolve("libtrial_gcc.so"));
    Files.createSymbolicLink(
        aliases.resolve("ld-linux-aarch64.so.1"), lib.resolve("libtrial_loader.so"));
    System.setProperty("org.xerial.snappy.tempdir", temp.toString());
    System.load(lib.resolve("libgw_bamboo_experiment.so").toString());
    int error = initialize(lib.toString(), java.toString(), aliases.toString(), temp.toString());
    if (error != 0) {
      throw new IOException("Experimental GNU guest initialization failed with " + error);
    }
  }

  private static int currentLoadEntry() {
    for (StackTraceElement frame : Thread.currentThread().getStackTrace()) {
      if (frame.getClassName().equals("java.lang.System")) {
        if (frame.getMethodName().equals("load")) {
          return 1;
        }
        if (frame.getMethodName().equals("loadLibrary")) {
          return 2;
        }
      }
    }
    return 0;
  }
}
