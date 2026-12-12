package dev.glibcworker.borrowed;

import android.app.Activity;
import android.app.Instrumentation;
import android.content.Context;
import android.content.Intent;
import android.os.Bundle;
import android.os.Process;
import android.system.Os;
import android.util.Log;
import android.view.WindowManager;
import android.widget.TextView;
import dev.glibc.worker.GuestLibraries;
import dev.glibcworker.dualvm.RuntimeFiles;
import java.io.File;
import java.util.Arrays;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

public final class Runner extends Instrumentation {
  private static final CountDownLatch visible = new CountDownLatch(1);
  private boolean shellForeground;
  private boolean originalStubs;
  private boolean originalTls;
  private boolean originalInline;
  private boolean forceV3;
  private String jniMode;
  private boolean interpreted;
  private boolean destroyVm;
  private static native void runHotSpot(
      String nativeDirectory, String aliases, String files, boolean originalStubs,
      boolean originalTls, boolean originalInline, boolean interpreted, boolean destroyVm);

  public static final class Foreground extends Activity {
    @Override
    protected void onCreate(Bundle state) {
      super.onCreate(state);
      getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
      TextView status = new TextView(this);
      status.setText("Running the borrowed JNI regression");
      setContentView(status);
    }

    @Override
    protected void onResume() {
      super.onResume();
      visible.countDown();
    }
  }

  @Override
  public void onCreate(Bundle args) {
    super.onCreate(args);
    shellForeground = args != null && "true".equals(args.getString("shellForeground"));
    originalStubs = args != null && "off".equals(args.getString("guestWrappers"));
    originalTls = args != null && "off".equals(args.getString("guestTls"));
    forceV3 = args != null && "v3".equals(args.getString("guestInline"));
    originalInline = args != null && "off".equals(args.getString("guestInline"));
    jniMode = args == null ? "compat" : args.getString("guestJni", "compat");
    interpreted = args != null && "on".equals(args.getString("guestInterpreter"));
    destroyVm = args != null && "destroy".equals(args.getString("guestExit"));
    start();
  }

  private void exercise(Context context) throws Exception {
    if (!"Dalvik".equals(System.getProperty("java.vm.name"))) {
      throw new AssertionError("Expected ART");
    }

    int pid = Process.myPid();
    int tid = Process.myTid();
    String[] assets = context.getAssets().list("");
    if (shellForeground || Arrays.asList(assets).contains("sqlite.jar")
        || Arrays.asList(assets).contains("snappy.jar")
        || Arrays.asList(assets).contains("zstd.jar") || Arrays.asList(assets).contains("boundary-cost")) {
      if (!shellForeground) {
        context.startActivity(
            new Intent(context, Foreground.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
      }
      if (!visible.await(shellForeground ? 20 : 5, TimeUnit.SECONDS)) {
        throw new IllegalStateException("Codec test could not come to the foreground");
      }
    }
    String nativeDirectory = context.getApplicationInfo().nativeLibraryDir;
    File files = context.getFilesDir();
    RuntimeFiles.prepareJre(context);
    for (String asset : new String[] {"launcher.jar", "methods.jar", "helpers.jar", "images.tsv"}) {
      RuntimeFiles.extract(context, asset);
    }
    for (String asset : new String[] {"snappy.jar", "lz4.jar", "zstd.jar", "sqlite.jar"}) {
      if (Arrays.asList(assets).contains(asset)) {
        RuntimeFiles.extract(context, asset);
      } else {
        // Reinstalling the test APK retains files from the previous selection.
        File stale = new File(files, asset);
        if (stale.exists() && !stale.delete()) throw new IllegalStateException("Stale " + asset);
      }
    }

    File aliases = GuestLibraries.prepare(
        files, new File(nativeDirectory), context.getAssets().open("glibc-libs.tsv"));
    Os.setenv("GW_TEST_JNI_MODE", jniMode, true);
    if (forceV3) Os.setenv("GW_TEST_FORCE_V3", "1", true);
    Os.setenv("GW_DOMAIN_JAR",
        new File(files, "launcher.jar") + ":" + new File(files, "helpers.jar"), true);
    System.loadLibrary("borrowed_test");
    runHotSpot(nativeDirectory, aliases.toString(), files.toString(), originalStubs,
        originalTls, originalInline, interpreted, destroyVm);
    if (pid != Process.myPid() || tid != Process.myTid()) {
      throw new AssertionError("ART carrier changed");
    }
  }

  @Override
  public void onStart() {
    Bundle result = new Bundle();
    int status = Activity.RESULT_CANCELED;
    try {
      exercise(getTargetContext());
      result.putString("borrowed_sdk", "PASS pid=" + Process.myPid());
      status = Activity.RESULT_OK;
    } catch (Throwable error) {
      result.putString("borrowed_sdk_error", Log.getStackTraceString(error));
    }
    finish(status, result);
  }
}
