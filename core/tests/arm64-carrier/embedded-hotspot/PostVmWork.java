package dev.glibcworker.dualvm;

import android.os.Debug;
import android.os.Process;
import android.os.SystemClock;
import android.util.Log;
import java.io.File;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/** ART collection and method sampling after control has returned from HotSpot. */
final class PostVmWork {
  private static volatile byte[] published;
  private final CountDownLatch ready = new CountDownLatch(1);
  private volatile boolean running = true;
  private int tid;

  private void sampleWindow() {
    tid = Process.myTid();
    ready.countDown();
    while (running) {
      // Keep the target frame on the managed stack until the sampler stops.
    }
  }

  private static long collections() {
    return Long.parseLong(Debug.getRuntimeStat("art.gc.gc-count"));
  }

  private static long allocationGc() {
    long before = collections();
    byte[][] live = new byte[128][];
    for (int batch = 0; batch < 512; batch++) {
      for (int i = 0; i < live.length; i++) {
        live[i] = new byte[4096];
        published = live[i];
      }

      long delta = collections() - before;
      if (delta > 0) {
        return delta;
      }
    }
    throw new AssertionError("No ART collection within 256 MiB of allocation");
  }

  static void check(File directory, String nonce) throws Exception {
    long delta = allocationGc();
    File trace = new File(directory, "post-vm-" + nonce + ".trace");
    PostVmWork work = new PostVmWork();
    Thread target = new Thread(work::sampleWindow, "art-after-vm");
    target.start();

    try {
      if (!work.ready.await(3, TimeUnit.SECONDS)) {
        throw new AssertionError("Sampling target did not start");
      }
      Debug.startMethodTracingSampling(trace.getPath(), 4 * 1024 * 1024, 1000);
      try {
        SystemClock.sleep(150);
      } finally {
        Debug.stopMethodTracing();
      }
    } finally {
      work.running = false;
      target.join(3000);
    }

    if (target.isAlive() || trace.length() == 0) {
      throw new AssertionError("Incomplete ART sampling window");
    }
    Log.i("GWDualVM",
        "POST_VM_WORK nonce=" + nonce + " pid=" + Process.myPid() + " tid=" + work.tid
            + " collections=" + delta + " trace_bytes=" + trace.length());
  }
}
