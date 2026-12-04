package dev.glibcworker.hosttp;

import android.os.Debug;
import android.os.SystemClock;
import android.util.Log;
import java.io.File;
import java.util.function.BooleanSupplier;

final class ArtEvents {
  private static native int configure(boolean gc, boolean observer, Class<?> probe);
  private static native long awaitWindow();
  private static native boolean samplePc();
  private static native boolean gcWitnessed();
  private static native int suspendTarget(Thread target);
  private static native int resumeTarget(Thread target);
  private static native boolean checkSuspended(Thread target);
  private static native void releaseWindow();
  private static native boolean atCallback();
  private static native boolean parkedAtJni(Thread target);
  private static native boolean finishObservation(boolean gc);

  // Escaping allocations keep real heap pressure even under optimizing ART.
  private static volatile byte[] published;

  static void enable(String event, boolean observer) throws Exception {
    if (!event.equals("gc") && !event.equals("suspend") && !event.equals("sample")) {
      throw new IllegalArgumentException(event);
    }
    Log.i("GWHostTP", "art_event=" + event + " pc_observer=" + observer);
    Debug.attachJvmtiAgent("libeventagent.so", null, ArtEvents.class.getClassLoader());
    int rc = configure(event.equals("gc"), observer, Probe.class);
    if (rc != 0) {
      throw new AssertionError("JVMTI configure " + rc);
    }
  }

  private static void allocationGc() {
    long start = Long.parseLong(Debug.getRuntimeStat("art.gc.gc-count"));
    byte[][] live = new byte[768][];
    int n = 0;
    while ((!gcWitnessed() || Long.parseLong(Debug.getRuntimeStat("art.gc.gc-count")) == start)
        && n < 131072) {
      for (int batch = 0; batch < 64; batch++, n++) {
        live[n % live.length] = new byte[8192];
        published = live[n % live.length];
      }
    }
    long collections = Long.parseLong(Debug.getRuntimeStat("art.gc.gc-count")) - start;
    Log.i("GWHostTP", "art_allocations_kib=" + n * 8 + " collections=" + collections);
    if (collections == 0 || !gcWitnessed()) {
      throw new AssertionError("allocation-driven GC not observed");
    }
  }

  private static void suspension(Thread target, BooleanSupplier callbackEntered)
      throws InterruptedException {
    int err = suspendTarget(target);
    if (err != 0) {
      throw new AssertionError("SuspendThread " + err);
    }
    try {
      if (!checkSuspended(target) || !samplePc()) {
        throw new AssertionError("suspended target");
      }
      releaseWindow();
      long deadline = SystemClock.elapsedRealtime() + 2000;
      while (!atCallback() && SystemClock.elapsedRealtime() < deadline) {
        Thread.sleep(1);
      }
      Thread.sleep(40);
      if (!parkedAtJni(target) || callbackEntered.getAsBoolean()) {
        throw new AssertionError("suspension at JNI transition");
      }
      Log.i("GWHostTP", "art_suspend callback_pending=1 java_entered=0");
    } finally {
      int resume = resumeTarget(target);
      if (resume != 0) {
        throw new AssertionError("ResumeThread " + resume);
      }
    }
  }

  static void measure(String event, Thread target, File files, BooleanSupplier callbackEntered)
      throws Exception {
    boolean measured;
    try {
      if (awaitWindow() == 0) {
        throw new AssertionError("Guest loop not reached");
      }
      switch (event) {
        case "gc":
          allocationGc();
          break;
        case "suspend":
          suspension(target, callbackEntered);
          break;
        case "sample":
          File trace = new File(files, "art-sampling.trace");
          if (trace.exists() && !trace.delete()) {
            throw new AssertionError("stale method trace");
          }
          Debug.startMethodTracingSampling(trace.getPath(), 8 * 1024 * 1024, 1000);
          try {
            for (int n = 0; n < 8; n++) {
              if (!samplePc()) {
                throw new AssertionError("sampler target PC");
              }
              Thread.sleep(25);
            }
          } finally {
            Debug.stopMethodTracing();
          }
          Log.i("GWHostTP", "art_sampling bytes=" + trace.length());
          break;
        default:
          throw new IllegalArgumentException(event);
      }
    } finally {
      try {
        measured = finishObservation(event.equals("gc"));
      } finally {
        releaseWindow();
      }
    }
    if (!measured) {
      throw new AssertionError("observer " + event);
    }
  }
}
