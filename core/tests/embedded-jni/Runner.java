package dev.glibcworker.embeddedload;

import android.app.Activity;
import android.app.Instrumentation;
import android.content.Context;
import android.content.Intent;
import android.os.Bundle;
import android.os.Process;
import android.system.Os;
import android.util.Log;
import android.view.WindowManager;
import dev.glibcworker.dualvm.RuntimeFiles;
import java.io.File;

public class Runner extends Instrumentation {
  private Bundle options;
  private static native String exercise(String mode, int carrierSignal, int carrierFault);

  public static final class Foreground extends Activity {
    @Override
    public void onCreate(Bundle state) {
      super.onCreate(state);
      getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
    }
  }

  @Override
  public void onCreate(Bundle arguments) {
    super.onCreate(arguments);
    options = arguments;
    start();
  }

  protected final String runProbe(Context context) throws Exception {
    String mode = options.getString("mode");
    String nonce = options.getString("nonce");
    boolean bundled = "bundled".equals(mode);
    boolean codec = "zstd".equals(mode) || "lz4".equals(mode);
    boolean nativeSignal = "true".equals(options.getString("carrier-signal"));
    boolean waitSignal = "true".equals(options.getString("carrier-wait"));
    boolean compatibility = "true".equals(options.getString("carrier-compat"));
    boolean recovery = "true".equals(options.getString("carrier-recovery"));
    String javaSignal = options.getString("carrier-java", "");
    int carrierSignal = 0;
    if (recovery) {
      carrierSignal = 6;
    } else if (compatibility) {
      carrierSignal = 5;
    } else if (waitSignal) {
      carrierSignal = 4;
    } else if ("interpreted".equals(javaSignal)) {
      carrierSignal = 3;
    } else if ("compiled".equals(javaSignal)) {
      carrierSignal = 2;
    } else if (nativeSignal) {
      carrierSignal = 1;
    }
    int carrierFault = Integer.parseInt(options.getString("carrier-fault", "0"));
    boolean worker = "worker-pinned".equals(mode) || "worker-unpinned".equals(mode)
        || "worker-pthread-exit".equals(mode) || "worker-async".equals(mode);
    if (!(bundled || codec || worker || "absolute".equals(mode) || "logical".equals(mode))
        || nonce == null || !nonce.matches("[0-9a-f]{32}")
        || ((carrierSignal != 0 || carrierFault != 0) && !bundled)
        || (carrierSignal != 0 && carrierFault != 0) || (nativeSignal && !javaSignal.isEmpty())
        || (waitSignal && (nativeSignal || !javaSignal.isEmpty()))
        || (compatibility && (nativeSignal || waitSignal || !javaSignal.isEmpty()))
        || (recovery && (compatibility || waitSignal || nativeSignal || !javaSignal.isEmpty()))
        || (!javaSignal.isEmpty() && carrierSignal < 2)) {
      throw new IllegalArgumentException("Expected a supported load mode and a run nonce");
    }
    String lib = context.getApplicationInfo().nativeLibraryDir;
    String files = context.getFilesDir().toString();
    String lookup = new File(files, "native").toString();
    int pid = Process.myPid();
    int tid = Process.myTid();
    if (!"Dalvik".equals(System.getProperty("java.vm.name"))) {
      throw new AssertionError("Expected the Android app VM");
    }
    String start = "ART_BEGIN nonce=" + nonce + " mode=" + mode + " pid=" + pid;
    Log.i("GWEmbedded", start);
    Bundle progress = new Bundle();
    progress.putString("art_begin", start);
    sendStatus(1, progress);

    RuntimeFiles.prepareJre(context);
    String release = codec ? mode : "snappy";
    for (String jar :
        new String[] {"payload.jar", "helpers.jar", "android-helpers.jar", release + ".jar"}) {
      RuntimeFiles.extract(context, jar);
    }
    if (bundled || codec) {
      File tmp = new File(context.getCacheDir(), release + "-" + nonce);
      if (!tmp.mkdir() || !new File(lookup).mkdir()) {
        throw new IllegalStateException("Expected fresh extraction and library directories");
      }
      Os.setenv("GW_SNAPPY_TMPDIR", tmp.getCanonicalPath(), true);
    } else if (!worker) {
      RuntimeFiles.link(lookup, "libsnappyjava.so", lib + "/libtrial_snappy.so");
    }

    Os.setenv("GW_EMBEDDED_LIBDIR", lib, true);
    String aliases = RuntimeFiles.guestAliases(context);
    if ("zstd".equals(mode)) {
      RuntimeFiles.link(aliases, "libpthread.so.0", lib + "/libtrial_pthread.so");
    }
    File gcc = new File(lib, "libtrial_gcc.so");
    if (worker && gcc.isFile()) {
      RuntimeFiles.link(aliases, "libgcc_s.so.1", gcc.toString());
    }
    Os.setenv("GW_GUEST_ALIASES", aliases, true);
    Os.setenv("GW_SNAPPY_LIBDIR", lookup, true);
    Os.setenv("GW_SNAPPY_IMAGE", lookup + "/libsnappyjava.so", true);
    Os.setenv("GW_SNAPPY_JAR", files + "/" + release + ".jar", true);
    Os.setenv("GW_DOMAIN_JAR",
        files + "/payload.jar:" + files + "/helpers.jar:" + files + "/android-helpers.jar", true);
    if (bundled && "true".equals(options.getString("linux-resource"))) {
      Os.setenv("GW_SNAPPY_LINUX_RESOURCE", "1", true);
    }

    System.loadLibrary("embeddedload");
    String result = exercise(mode, carrierSignal, carrierFault);
    if (result == null || pid != Process.myPid() || tid != Process.myTid()
        || !"Dalvik".equals(System.getProperty("java.vm.name"))) {
      throw new AssertionError("Failed to return to the original ART thread");
    }
    return "nonce=" + nonce + " pid=" + pid + " art_tid=" + tid + " " + result;
  }

  @Override
  public void onStart() {
    Bundle result = new Bundle();
    Activity foreground = null;
    int status = Activity.RESULT_CANCELED;
    try {
      // Some Android systems freeze a headless instrumentation process even
      // while it is running. Keep this disposable app in the foreground.
      Intent intent = new Intent(getTargetContext(), Foreground.class);
      intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
      foreground = startActivitySync(intent);
      result.putString("embedded", runProbe(getTargetContext()));
      status = Activity.RESULT_OK;
    } catch (Throwable failure) {
      result.putString("embedded_error", Log.getStackTraceString(failure));
    } finally {
      if (foreground != null) {
        runOnMainSync(foreground::finish);
      }
    }
    finish(status, result);
  }
}
