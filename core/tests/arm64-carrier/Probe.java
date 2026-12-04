package dev.glibcworker.hosttp;

import android.app.Activity;
import android.content.Context;
import android.os.Bundle;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;
import java.io.File;

public final class Probe extends Activity {
  private static native boolean start(String lib, String aliases, Class<?> original);
  private static native int carrier(int index);
  private static native boolean verify(Class<?> original);

  private static final class Original {
    static native long hash(java.nio.ByteBuffer buffer, int offset, int length, long seed);
  }
  private static volatile int[] managedArray;
  private static volatile boolean callbackEntered;

  private static int afterSignal(int value) {
    callbackEntered = true;
    java.nio.ByteBuffer b = java.nio.ByteBuffer.allocateDirect(4);
    b.put(new byte[] {0, 97, 98, 99});
    long hash = Original.hash(b, 1, 3, 0);
    Log.i("GWHostTP", "gnu_jni_xxh64_abc=" + Long.toHexString(hash));
    if (hash != 0x44bc2cf5ad770999L) {
      return -2;
    }
    try {
      return managedArray[value];
    } catch (NullPointerException expected) {
      return Thread.currentThread().getName().equals("tp-0") ? value + 1 : -1;
    }
  }

  private static void alias(String dir, String name, String target) throws ErrnoException {
    String path = new File(dir, name).toString();
    try {
      Os.symlink(target, path);
    } catch (ErrnoException e) {
      if (e.errno != OsConstants.EEXIST) {
        throw e;
      }
      if (!Os.readlink(path).equals(target)) {
        if (!new File(path).delete()) {
          throw e;
        }
        Os.symlink(target, path);
      }
    }
  }

  @Override
  public void onCreate(Bundle state) {
    super.onCreate(state);
    String run = getIntent().getStringExtra("run");
    if (run == null || run.equals(getPreferences(0).getString("last", null))) {
      try {
        byte[] bytes =
            java.nio.file.Files.readAllBytes(new File(getFilesDir(), "last-signal.bin").toPath());
        java.nio.ByteBuffer data =
            java.nio.ByteBuffer.wrap(bytes).order(java.nio.ByteOrder.LITTLE_ENDIAN);
        StringBuilder trace = new StringBuilder("last unexpected signal");
        while (data.remaining() >= 8) {
          trace.append(" ").append(Long.toHexString(data.getLong()));
        }
        Log.i("GWHostTP", trace.toString());
      } catch (Exception ignored) {
      }
      return;
    }
    if (!getPreferences(0).edit().putString("last", run).commit()) {
      return;
    }
    new Thread(() -> run(this, run, null, false), "host-tp-coordinator").start();
  }

  static boolean run(Context context, String run, String event, boolean observe) {
    Log.i("GWHostTP", "BEGIN=" + run);
    try {
      System.loadLibrary("hostprobe");
      String lib = context.getApplicationInfo().nativeLibraryDir;
      String files = context.getFilesDir().toString();
      alias(files, "libm.so.6", lib + "/libtrial_m.so");
      alias(files, "libc.so.6", lib + "/libtrial_libc.so");
      alias(files, "ld-linux-aarch64.so.1", lib + "/libtrial_loader.so");
      if (event != null) {
        ArtEvents.enable(event, observe);
      }
      if (!start(lib, files, Original.class)) {
        throw new AssertionError("start");
      }

      int[] results = {-1, -1};
      Thread[] threads = new Thread[results.length];
      for (int i = 0; i < threads.length; i++) {
        final int index = i;
        threads[i] = new Thread(() -> results[index] = carrier(index), "tp-" + i);
        threads[i].start();
      }
      if (event != null) {
        ArtEvents.measure(event, threads[0], context.getFilesDir(), () -> callbackEntered);
      }
      for (Thread t : threads) {
        t.join(25000);
      }
      for (Thread t : threads) {
        if (t.isAlive()) {
          throw new AssertionError("carrier timeout: " + t.getName());
        }
      }
      boolean passed = verify(Original.class) && results[0] == 0 && results[1] == 0;
      Log.i("GWHostTP",
          "RESULT=" + (passed ? "PASS" : "FAIL") + " carriers=" + results[0] + "," + results[1]);
      return passed;
    } catch (Throwable e) {
      Log.e("GWHostTP", "RESULT=FAIL", e);
      return false;
    }
  }
}
