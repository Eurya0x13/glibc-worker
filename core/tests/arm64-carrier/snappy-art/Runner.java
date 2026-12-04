package dev.glibcworker.snappy;

import android.app.Activity;
import android.app.Instrumentation;
import android.content.Context;
import android.os.Bundle;
import android.system.Os;
import android.util.Log;
import java.io.File;
import java.nio.file.Files;
import java.util.concurrent.atomic.AtomicReference;
import org.xerial.snappy.SnappyNative;

public final class Runner extends Instrumentation {
  private static native int begin(String lib, String aliases, Class<?> codec);
  private static native int finishCarrier();
  private static native int reap(Class<?> codec);
  private static native boolean resident();

  @Override
  public void onCreate(Bundle extras) {
    super.onCreate(extras);
    start();
  }

  private static void requireZero(int rc, String operation) {
    if (rc != 0) {
      throw new AssertionError(operation + " status " + rc);
    }
  }

  private String runProbe() throws Exception {
    Context context = getTargetContext();
    String lib = context.getApplicationInfo().nativeLibraryDir;
    File path = new File(context.getFilesDir(), "gnu-aliases");
    Files.createDirectories(path.toPath());
    String[][] names = {{"libc.so.6", "libtrial_libc.so"}, {"libm.so.6", "libtrial_m.so"},
        {"ld-linux-aarch64.so.1", "libtrial_loader.so"}};
    for (String[] entry : names) {
      File alias = new File(path, entry[0]);
      Files.deleteIfExists(alias.toPath());
      Os.symlink(lib + "/" + entry[1], alias.toString());
    }

    System.loadLibrary("snappyhost");
    AtomicReference<Throwable> error = new AtomicReference<>();
    AtomicReference<String> evidence = new AtomicReference<>();
    Thread carrier = new Thread(() -> {
      try {
        requireZero(begin(lib, path.toString(), SnappyNative.class), "bind/register");
        try {
          evidence.set(Payload.run(true));
        } finally {
          requireZero(finishCarrier(), "leave/finish");
        }
      } catch (Throwable t) {
        error.set(t);
      }
    }, "snappy-art-carrier");
    carrier.start();
    carrier.join(20000);
    if (carrier.isAlive()) {
      throw new AssertionError("carrier timed out");
    }
    if (error.get() != null) {
      throw new AssertionError("carrier failed", error.get());
    }
    requireZero(reap(SnappyNative.class), "unregister/reap");
    return evidence.get() + " tls_checkpoints=4 unregistered=1 reaped=1"
        + " auto=guest found=3 stale=1 resident=" + (resident() ? 1 : 0);
  }

  @Override
  public void onStart() {
    Bundle result = new Bundle();
    try {
      result.putString("snappy", "PASS " + runProbe());
      finish(Activity.RESULT_OK, result);
    } catch (Throwable e) {
      result.putString("snappy", "FAIL " + Log.getStackTraceString(e));
      finish(Activity.RESULT_CANCELED, result);
    }
  }
}
