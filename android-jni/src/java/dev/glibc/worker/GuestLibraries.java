package dev.glibc.worker;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;
import java.nio.file.DirectoryStream;
import java.nio.file.FileAlreadyExistsException;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.security.MessageDigest;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.regex.Pattern;

/** Prepares GNU loader search entries for the Guest libraries installed with the app. */
public final class GuestLibraries {
  private GuestLibraries() {}

  private static final Pattern ALIAS =
      Pattern.compile("(lib|ld-linux)[A-Za-z0-9_.+-]+\\.so(\\.[0-9]+)*");
  private static final Pattern IMAGE = Pattern.compile("libguest_[a-z0-9_]+\\.so");
  private static final Pattern DIGEST = Pattern.compile("[0-9a-f]{64}");

  /**
   * Completes HotSpot's lazy networking and NIO signal registrations before starting an
   * ARM64 borrowed carrier that uses x18. Supply any readable regular file from startup.
   */
  public static void prepareSignalRegistrations(String readableFile) throws IOException {
    // Loading libnet and first using a FileChannel can each set SIGRTMAX - 2.
    // https://github.com/openjdk/jdk17u/blob/master/src/java.base/unix/native/libnio/ch/NativeThread.c
    InetAddress.getLoopbackAddress();
    try (FileInputStream input = new FileInputStream(readableFile)) {
      input.getChannel().size();
    }
  }

  /**
   * Verifies bundled Guest libraries against the matching glibc-libs.tsv asset and closes the
   * stream. The return value is a directory under privateStorage for use in the Guest library path.
   * nativeDirectory is the installed nativeLibraryDir (or the native files in a desktop package).
   */
  public static File prepare(File privateStorage, File nativeDirectory, InputStream catalog)
      throws IOException {
    Map<String, Path> aliases = new LinkedHashMap<>();
    MessageDigest key = GuestImages.newDigest();
    try (BufferedReader rows =
             new BufferedReader(new InputStreamReader(catalog, StandardCharsets.US_ASCII))) {
      Path installed = nativeDirectory.toPath().toRealPath();
      key.update(installed.toString().getBytes(StandardCharsets.UTF_8));
      key.update((byte) 0);

      GuestImages.FileHasher hasher = new GuestImages.FileHasher();
      String row;
      while ((row = rows.readLine()) != null) {
        parseAlias(row, installed, aliases, hasher);
        key.update(row.getBytes(StandardCharsets.US_ASCII));
        key.update((byte) '\n');
      }
    }
    if (aliases.isEmpty()) {
      throw new IOException("Empty Guest library catalog");
    }

    Path storage = Files.createDirectories(privateStorage.toPath().toAbsolutePath());
    Path directory = storage.resolve("glibc-libs-" + GuestImages.digestHex(key));
    prepareLinks(directory, aliases);
    return directory.toFile();
  }

  private static void parseAlias(String row, Path installed, Map<String, Path> aliases,
                                 GuestImages.FileHasher hasher) throws IOException {
    String[] fields = row.split("\t", -1);
    if (fields.length != 3 || !ALIAS.matcher(fields[0]).matches()
        || !IMAGE.matcher(fields[1]).matches() || !DIGEST.matcher(fields[2]).matches()) {
      throw new IOException("Invalid Guest library catalog entry: " + row);
    }
    if (aliases.containsKey(fields[0])) {
      throw new IOException("Conflicting Guest library alias: " + fields[0]);
    }

    Path image = installed.resolve(fields[1]);
    if (!Files.isRegularFile(image, LinkOption.NOFOLLOW_LINKS)
        || !fields[2].equals(hasher.sha256(image.toFile()))) {
      throw new IOException("Installed Guest library does not match catalog: " + image);
    }
    aliases.put(fields[0], image);
  }

  private static void prepareLinks(Path directory, Map<String, Path> aliases) throws IOException {
    boolean reuse = false;
    try {
      Files.createDirectory(directory);
    } catch (FileAlreadyExistsException existing) {
      if (!Files.isDirectory(directory, LinkOption.NOFOLLOW_LINKS)) {
        throw existing;
      }
      reuse = true;
    }

    // Concurrent startups publish the same links. A later call can finish interrupted staging.
    for (Map.Entry<String, Path> alias : aliases.entrySet()) {
      Path link = directory.resolve(alias.getKey());
      Path target = alias.getValue();
      if (reuse && Files.isSymbolicLink(link) && target.equals(Files.readSymbolicLink(link))) {
        continue;
      }
      try {
        Files.createSymbolicLink(link, target);
      } catch (FileAlreadyExistsException existing) {
        if (!Files.isSymbolicLink(link) || !target.equals(Files.readSymbolicLink(link))) {
          throw new IOException("Conflicting Guest library alias: " + link, existing);
        }
      }
    }

    try (DirectoryStream<Path> contents = Files.newDirectoryStream(directory)) {
      for (Path entry : contents) {
        if (!aliases.containsKey(entry.getFileName().toString())) {
          throw new IOException("Unexpected Guest library alias entry: " + entry);
        }
      }
    }
  }
}
