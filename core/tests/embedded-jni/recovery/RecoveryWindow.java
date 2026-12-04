package probe.snappy;

import java.util.concurrent.atomic.AtomicBoolean;

final class RecoveryWindow {
  private static final class Transfer extends Error {}

  private static final Object JAVA_LOCK = new Object();
  private static final Object INNER_LOCK = new Object();
  private static final Object JNI_LOCK = new Object();
  private static final RecoveryWindow RECEIVER = new RecoveryWindow();
  private static final Error REPLACEMENT = new AssertionError("replacement");
  private static int outerFinally;
  private static int innerFinally;
  private static int innerContinued;
  private static int outerContinued;

  private static native int runNative(int kind, int behavior);

  private static native int request();

  static void enter(int behavior) {
    synchronized (JAVA_LOCK) {
      try {
        Object local = new Object();
        enterInner(behavior != 3, local);
        if (local != returnedToken || !Thread.holdsLock(JAVA_LOCK)) {
          throw new AssertionError("Lost outer Java frame");
        }
        returnedToken = null;
        ++outerContinued;
      } catch (Transfer transfer) {
        if (behavior == 1) {
          return;
        }
        if (behavior == 2) {
          throw REPLACEMENT;
        }
        throw transfer;
      } finally {
        ++outerFinally;
      }
    }
  }

  static boolean enterBoolean(int behavior) {
    enter(behavior);
    return true;
  }

  void enterInstance(int behavior) {
    enter(behavior);
  }

  Object enterObject(int behavior) {
    enter(behavior);
    return this;
  }

  private static Object returnedToken;

  private static void enterInner(boolean transfer, Object local) {
    synchronized (INNER_LOCK) {
      try {
        int status = request();
        if (status != 0) {
          throw new AssertionError("Guest callback status " + status);
        }
        if (transfer) {
          throw new AssertionError("Transfer returned to Java");
        }
        if (!Thread.holdsLock(INNER_LOCK) || !Thread.holdsLock(JAVA_LOCK)) {
          throw new AssertionError("Lost a live Java monitor");
        }
        returnedToken = local;
        ++innerContinued;
      } finally {
        ++innerFinally;
      }
    }
  }

  private static void acquireMonitors(AtomicBoolean entered) {
    synchronized (JAVA_LOCK) {
      synchronized (INNER_LOCK) {
        synchronized (JNI_LOCK) {
          entered.set(true);
        }
      }
    }
  }

  static boolean check(int expected, int continued) throws InterruptedException {
    if (outerFinally != expected || innerFinally != expected || outerContinued != continued
        || innerContinued != continued) {
      return false;
    }

    AtomicBoolean entered = new AtomicBoolean();
    Thread waiter = new Thread(() -> acquireMonitors(entered));
    waiter.setDaemon(true);
    waiter.start();
    waiter.join(2000);

    return entered.get() && !waiter.isAlive();
  }
}
