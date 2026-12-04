package dev.glibcworker.dualvm;

import android.app.Activity;
import android.content.Context;
import android.os.Bundle;
import android.system.Os;
import android.util.Log;
import java.util.function.Consumer;

public final class Probe extends Activity {
  private static final String TAG = "GWDualVM";
  private static native int run(int pid, boolean guest, boolean destroy, boolean reduced,
      boolean retained, boolean stream, int observation);
  private static native boolean checkManaged(boolean last);
  private static native int reuse(int pid);
  private static native int afterReturn(int pid, String marker);

  private static boolean probe(Context context, boolean guest, boolean destroy, boolean reduced,
      boolean retained, boolean stream, boolean exceptions, boolean mapped, boolean prime,
      String nonce, String entry) {
    int pid = android.os.Process.myPid();
    String vmName = System.getProperty("java.vm.name");
    Log.i(TAG,
        "ART_BEGIN nonce=" + nonce + " pid=" + pid + " name=" + vmName + " guest=" + guest
            + " destroy=" + destroy + " xrs=" + reduced + " retained=" + retained
            + " stream=" + stream + " exceptions=" + exceptions + " mapped=" + mapped
            + " prime=" + prime + " entry=" + entry);
    try {
      if (prime && !mapped) {
        throw new IllegalArgumentException("mapped control requires the mapped-file case");
      }
      if ((exceptions || mapped) && (!retained || stream || (exceptions && mapped))) {
        throw new IllegalArgumentException(
            "the optional observation requires its own retained VM control");
      }
      if (stream && !retained) {
        throw new IllegalArgumentException("stream requires retained HotSpot");
      }
      if (retained && (!guest || !reduced || destroy)) {
        throw new IllegalArgumentException("retained requires GNU, -Xrs and a live HotSpot");
      }
      RuntimeFiles.prepareJre(context);
      RuntimeFiles.extract(context, "payload.jar");
      String files = context.getFilesDir().toString();
      if (guest) {
        RuntimeFiles.guestAliases(context);
      }
      Os.setenv("GW_DOMAIN_JAR", files + "/payload.jar", true);
      Os.setenv("GW_DUAL_ALIAS", files + "/guest", true);
      System.loadLibrary("dualvm");
      int observation = exceptions ? 1 : (prime ? 3 : (mapped ? 2 : 0));
      int status = run(pid, guest, destroy, reduced, retained, stream, observation);
      boolean art = pid == android.os.Process.myPid() && "Dalvik".equals(vmName)
          && vmName.equals(System.getProperty("java.vm.name")) && afterReturn(pid, "ART") == 42;
      if (exceptions && status == 0 && art) {
        art = checkManaged(false);
      }
      if ((destroy || retained) && status == 0 && art) {
        PostVmWork.check(context.getFilesDir(), nonce);
        if (retained) {
          status = reuse(pid);
          art = status == 0 && afterReturn(pid, "END") == 42 && (!exceptions || checkManaged(true));
        }
      }
      Log.i(
          TAG, "ART_RESUMED pid=" + pid + " tid=" + android.os.Process.myTid() + " name=" + vmName);
      Log.i(TAG,
          "RESULT=" + (art && status == 0 ? "PASS" : "FAIL") + " pid=" + pid + " guest=" + guest
              + " nonce=" + nonce + " status=" + status);
      return art && status == 0;
    } catch (Throwable error) {
      Log.e(TAG, "RESULT=FAIL nonce=" + nonce + " pid=" + pid, error);
      return false;
    }
  }

  private static boolean flag(Bundle options, String key) {
    // Activity extras carry booleans; am instrument -e supplies strings.
    Object value = options.get(key);
    return Boolean.TRUE.equals(value) || "true".equals(value);
  }

  static void launch(Context context, Bundle options, String entry, Consumer<Boolean> completion) {
    String nonce = options == null ? null : options.getString("nonce");
    if (nonce == null || !nonce.matches("[0-9a-f]{32}")) {
      completion.accept(false);
      return;
    }
    new Thread(() -> {
      boolean passed =
          probe(context, flag(options, "guest"), flag(options, "destroy"), flag(options, "xrs"),
              flag(options, "retained"), flag(options, "stream"), flag(options, "exceptions"),
              flag(options, "mapped"), flag(options, "prime"), nonce, entry);
      completion.accept(passed);
    }, "art-dual-vm").start();
  }

  @Override
  public void onCreate(Bundle state) {
    super.onCreate(state);
    launch(this, getIntent().getExtras(), "activity", passed -> {});
  }
}
