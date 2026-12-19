import dev.glibc.worker.GuestImages;
import java.io.IOException;
import java.nio.file.*;
import java.util.HashMap;
import java.util.Map;

final class PrivateImageProbe {
  private static Path resolve(Path file) {
    return Paths.get(GuestImages.resolve(file.toString()));
  }

  private static void reject(Path file) {
    try {
      resolve(file);
      throw new AssertionError("Unexpected image admission: " + file);
    } catch (UnsatisfiedLinkError expected) {
      // The loader must not retry a rejected Guest image via the system loader.
    }
  }

  public static void main(String[] args) throws IOException {
    Path base = Paths.get(args[0]).toRealPath();
    Path session = Files.createTempDirectory(base, "session-");
    Path installed = Files.createDirectory(base.resolve("installed"));
    Path catalog = Files.createFile(base.resolve("images.tsv"));
    Path original = base.resolve("module.so");
    Path request = Files.copy(original, session.resolve("request.so"));
    String hash = GuestImages.sha256(original.toFile());
    long size = Files.size(original);

    Map<String, Long> pins = new HashMap<>();
    pins.put(hash, size);
    if (args.length == 1) {
      GuestImages.configure(installed.toString(), catalog.toString(), false);
      reject(base.resolve("no-writer.fifo"));
      reject(request);
      try {
        GuestImages.allowPrivateImages(session.toFile(), pins);
        throw new AssertionError("Accepted late approvals");
      } catch (IllegalStateException expected) {
        return;
      }
    }

    GuestImages.allowPrivateImages(session.toFile(), pins);
    pins.clear();
    GuestImages.configure(installed.toString(), catalog.toString(), false);
    reject(original);
    reject(Files.createSymbolicLink(session.resolve("escape.so"), original));
    reject(Files.createSymbolicLink(session.resolve("inside.so"), request));
    int mode = (int) Files.getAttribute(request, "unix:mode");
    Object inode = Files.getAttribute(request, "unix:ino");
    if (!resolve(request).equals(request) || !resolve(request).equals(request)
        || !inode.equals(Files.getAttribute(request, "unix:ino"))
        || mode != (int) Files.getAttribute(request, "unix:mode")
        || !hash.equals(GuestImages.sha256(request.toFile()))) {
      throw new AssertionError("Expected unchanged private image");
    }
    try (java.util.stream.Stream<Path> entries = Files.list(session)) {
      if (entries.count() != 3) throw new AssertionError("Unexpected staging files");
    }
    Files.write(request, new byte[(int) size]);
    reject(request);
    Files.copy(original, request, StandardCopyOption.REPLACE_EXISTING);

    Path bundled = Files.copy(original, installed.resolve("libfixture.so"));
    Files.write(catalog, (hash + "\t" + size + "\tlibfixture.so\n").getBytes("US-ASCII"));
    if (!resolve(request).equals(bundled)) throw new AssertionError("Catalog must win");
    Files.write(bundled, new byte[(int) size]);
    reject(request);
    Files.move(base.resolve("no-writer.fifo"), catalog, StandardCopyOption.REPLACE_EXISTING);
    reject(request);
  }
}
