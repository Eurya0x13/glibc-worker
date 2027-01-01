import dev.glibc.worker.GuestImages;
import dev.glibc.worker.GuestLibraries;
import java.io.ByteArrayInputStream;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;

final class AliasProbe {
  private static File prepare(File store, File installed, String catalog) throws IOException {
    return GuestLibraries.prepare(
        store, installed, new ByteArrayInputStream(catalog.getBytes(StandardCharsets.US_ASCII)));
  }

  private static void expectRejected(File store, File installed, String catalog)
      throws IOException {
    try {
      prepare(store, installed, catalog);
    } catch (IOException expected) {
      return;
    }
    throw new AssertionError("Invalid glibc alias configuration was accepted");
  }

  private static void checkDigest(Path store) throws IOException {
    // This input yields a leading zero byte and includes values above 0x7f.
    byte[] input = new byte[461];
    for (int i = 0; i < input.length; i++) input[i] = (byte) i;
    Path sample = Files.createTempFile(store, "digest-", ".bin");
    try {
      Files.write(sample, input);
      String digest = GuestImages.sha256(sample.toFile());
      if (!digest.equals("001a11b90172f934a7b71035b1b47811172106a096757c55c8c0570d53ce8aa1")) {
        throw new AssertionError("Unexpected SHA-256 encoding: " + digest);
      }
    } finally {
      Files.deleteIfExists(sample);
    }
  }

  private static void checkBatch(Path root, File store) throws IOException {
    Path lib = Files.createTempDirectory(root, "batch-");
    StringBuilder rows = new StringBuilder();
    int[] sizes = {1, 8193, 65535, 65536, 65537, 131073, 0};
    for (int size : sizes) {
      byte[] data = new byte[size];
      for (int i = 0; i < size; ++i) data[i] = (byte) (i + size);
      Path file = lib.resolve("libguest_batch" + size + ".so");
      Files.write(file, data);
      rows.append("libbatch").append(size).append(".so\t").append(file.getFileName())
          .append('\t').append(GuestImages.sha256(file.toFile())).append('\n');
    }

    String catalog = rows.toString();
    Path dir = prepare(store, lib.toFile(), catalog).toPath();
    Path missing = dir.resolve("libbatch65536.so");
    Files.delete(missing);
    prepare(store, lib.toFile(), catalog);
    Path expected = lib.toRealPath().resolve("libguest_batch65536.so");
    if (!Files.readSymbolicLink(missing).equals(expected)) {
      throw new AssertionError("Missing link was not repaired");
    }

    // A complete alias directory never excuses an unverified tail on a later launch.
    Path tail = lib.resolve("libguest_batch131073.so");
    byte[] changed = Files.readAllBytes(tail);
    changed[changed.length - 1] ^= 1;
    Files.write(tail, changed);
    expectRejected(store, lib.toFile(), catalog);
  }

  public static void main(String[] args) throws IOException {
    File store = new File(args[0]);
    File installed = new File(args[1]);
    String catalog = new String(Files.readAllBytes(new File(installed, "glibc-libs.tsv").toPath()),
        StandardCharsets.US_ASCII);
    File directory = prepare(store, installed, catalog);
    if (!prepare(store, installed, catalog).equals(directory)) {
      throw new AssertionError("Staging did not reuse the alias directory");
    }

    checkDigest(store.toPath());
    checkBatch(store.toPath(), store);
    expectRejected(store, installed, catalog + catalog);
    String badHash = "0000000000000000000000000000000000000000000000000000000000000000";
    expectRejected(store, installed, catalog.replaceFirst("[0-9a-f]{64}", badHash));

    Path link = new File(directory, "libdl.so.2").toPath();
    Path target = Files.readSymbolicLink(link);
    Files.delete(link);
    Files.createSymbolicLink(link, link.getFileName());
    expectRejected(store, installed, catalog);
    Files.delete(link);
    Files.createSymbolicLink(link, target);
    System.out.println(directory.getPath());
  }
}
