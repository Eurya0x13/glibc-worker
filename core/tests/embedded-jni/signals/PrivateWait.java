package probe.snappy;

import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.net.SocketTimeoutException;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

public final class PrivateWait {
  private PrivateWait() {}

  public static long exercise(int operation, int millis) throws Exception {
    if (operation == 3) {
      return socketTimeout(millis);
    }

    long start = System.nanoTime();
    switch (operation) {
      case 0:
        Thread.sleep(millis);
        break;
      case 1:
        Object monitor = new Object();
        synchronized (monitor) {
          monitor.wait(millis);
        }
        break;
      case 2:
        if (new CountDownLatch(1).await(millis, TimeUnit.MILLISECONDS)) {
          throw new AssertionError("The latch cannot complete");
        }
        break;
      default:
        throw new IllegalArgumentException("Unrecognized wait " + operation);
    }
    return System.nanoTime() - start;
  }

  private static long socketTimeout(int millis) throws Exception {
    InetAddress loopback = InetAddress.getByAddress(new byte[] {127, 0, 0, 1});
    try (ServerSocket listener = new ServerSocket(); Socket client = new Socket()) {
      listener.bind(new InetSocketAddress(loopback, 0));
      client.connect(listener.getLocalSocketAddress());
      try (Socket peer = listener.accept()) {
        client.setSoTimeout(millis);
        long start = System.nanoTime();
        long elapsed;
        try {
          client.getInputStream().read();
          throw new AssertionError("The peer has not sent any data");
        } catch (SocketTimeoutException expected) {
          elapsed = System.nanoTime() - start;
        }

        peer.getOutputStream().write(83);
        if (client.getInputStream().read() != 83) {
          throw new AssertionError("The socket must remain usable after timeout");
        }
        return elapsed;
      }
    }
  }
}
