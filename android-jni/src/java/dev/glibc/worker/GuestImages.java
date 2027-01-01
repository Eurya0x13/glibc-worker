package dev.glibc.worker;

import java.io.*;
import java.nio.charset.Charset;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.HashMap;
import java.util.Map;

/** Host-side image policy; the launcher explicitly chooses catalog or direct mode. */
public final class GuestImages {
  private GuestImages() {}

  private static final Charset PATH_CHARSET = platformPathCharset();

  private static Charset platformPathCharset() {
    // HotSpot's Unix file APIs use the native path encoding. Android uses UTF-8.
    String encoding = System.getProperty("sun.jnu.encoding");
    return encoding == null ? StandardCharsets.UTF_8 : Charset.forName(encoding);
  }

  static byte[] encodePath(String path) {
    return path.getBytes(PATH_CHARSET);
  }

  static String decodePath(byte[] path) {
    return new String(path, PATH_CHARSET);
  }

  /**
   * Immutable snapshot captured by configure; published once via the volatile field and never
   * mutated afterwards.
   */
  private static final class Configuration {
    final File directory, catalog;
    final boolean direct;

    Configuration(File directory, File catalog, boolean direct) {
      this.directory = directory;
      this.catalog = catalog;
      this.direct = direct;
    }
  }

  private static volatile Configuration configuration;

  // Published by the volatile configuration write. Never accept new approvals after startup.
  private static Path requestRoot;
  private static Map<String, Long> approvals;

  /**
   * Optional, before configure. The host supplies a private session directory and a trusted
   * SHA-256 to byte count map for audited ARM64 GNU images, never a list derived from requests.
   * Retain the directory until VM shutdown and remove it with the rest of the session.
   */
  public static synchronized void allowPrivateImages(File root, Map<String, Long> approved)
      throws IOException {
    if (configuration != null || approvals != null) {
      throw new IllegalStateException("Image policy already configured");
    }
    Path directory = root.toPath().toRealPath();
    if (!Files.isDirectory(directory) || directory.getParent() == null
        || (((int) Files.getAttribute(directory, "unix:mode")) & 0022) != 0) {
      throw new IOException("Expected a private Guest image directory");
    }
    Map<String, Long> pins = new HashMap<>(approved);
    for (Map.Entry<String, Long> pin : pins.entrySet()) {
      if (pin.getKey() == null || !pin.getKey().matches("[0-9a-f]{64}")
          || pin.getValue() == null || pin.getValue() <= 0) {
        throw new IOException("Invalid private Guest image approval");
      }
    }
    requestRoot = directory;
    approvals = pins;
  }

  /**
   * One-shot setup invoked from native code before any image load: canonicalizes both paths and
   * requires the installed directory (and, in catalog mode, the catalog file) to exist.
   */
  public static synchronized void configure(String directory, String catalog, boolean direct)
      throws IOException {
    if (configuration != null) {
      throw new IllegalStateException("Image policy already configured");
    }
    File dir = new File(directory).getCanonicalFile(), file = new File(catalog).getCanonicalFile();
    if (!dir.isDirectory() || (!direct && !file.isFile())) {
      throw new IOException("Image policy paths are unavailable");
    }
    if (direct && approvals != null) throw new IOException("Private Guest images require catalog mode");
    configuration = new Configuration(dir, file, direct);
  }

  private static void configureNative(byte[] directory, byte[] catalog, boolean direct)
      throws IOException {
    configure(decodePath(directory), decodePath(catalog), direct);
  }

  /**
   * Streams the file through SHA-256 and returns lowercase hex; the identity used for
   * content-matched catalog lookups.
   */
  public static String sha256(File file) throws IOException {
    return new FileHasher().sha256(file);
  }

  // One catalog preparation can reuse this scratch space until a read fails.
  static final class FileHasher {
    private final MessageDigest digest = newDigest();
    private final byte[] buffer = new byte[64 * 1024];

    String sha256(File file) throws IOException {
      // FileInputStream can block opening a FIFO before the first read.
      if (!file.isFile()) {
        throw new IOException("Expected a regular file for hashing");
      }
      try (InputStream in = new FileInputStream(file)) {
        int n;
        while ((n = in.read(buffer)) != -1) {
          digest.update(buffer, 0, n);
        }
      }
      return digestHex(digest);
    }
  }

  static MessageDigest newDigest() {
    try {
      return MessageDigest.getInstance("SHA-256");
    } catch (NoSuchAlgorithmException e) {
      throw new AssertionError(e);
    }
  }

  static String digestHex(MessageDigest digest) {
    byte[] bytes = digest.digest();
    char[] result = new char[bytes.length * 2];
    String hex = "0123456789abcdef";
    for (int i = 0; i < bytes.length; i++) {
      int value = bytes[i] & 255;
      result[i * 2] = hex.charAt(value >>> 4);
      result[i * 2 + 1] = hex.charAt(value & 15);
    }
    return new String(result);
  }

  /**
   * Routes one native image request: a file already inside the installed directory passes
   * through, direct mode accepts any path, and catalog mode additionally requires an exact
   * content-hash match. Rejections throw UnsatisfiedLinkError, which the native loader reports
   * as a load failure.
   */
  public static String resolve(String requested) {
    return resolve(requested, null);
  }

  private static String resolve(String requested, byte[] expected) {
    try {
      Configuration options = configuration;
      if (options == null) {
        throw new IOException("Image policy is not configured");
      }

      File file = new File(requested).getCanonicalFile();
      File installedDir = options.directory;
      if (installedDir.equals(file.getParentFile())) {
        return file.getPath();
      }
      if (options.direct) {
        System.out.println("GUEST_IMAGE_MAP disabled=1 requested=" + file);
        return file.getPath();
      }

      String hash = sha256(file);
      if (!options.catalog.isFile()) {
        throw new IOException("Guest image catalog is not a regular file");
      }
      for (String row : Files.readAllLines(options.catalog.toPath())) {
        String[] fields = row.split("\t");
        if (fields.length != 3 || !fields[0].equals(hash)
            || Long.parseLong(fields[1]) != file.length()) {
          continue;
        }
        if (!fields[2].matches("lib[A-Za-z0-9_.-]+\\.so")) {
          throw new IOException("Invalid installed image name");
        }
        File image = new File(installedDir, fields[2]).getCanonicalFile();
        if (!installedDir.equals(image.getParentFile()) || image.length() != file.length()
            || !hash.equals(sha256(image))) {
          throw new IOException("Installed image does not match catalog");
        }
        System.out.println(
            "GUEST_IMAGE_MAP sha256=" + hash + " requested=" + file + " installed=" + image);
        return image.getPath();
      }
      if (approvals != null && approvals.containsKey(hash)) {
        Path source = Paths.get(requested);
        if (!source.isAbsolute() || !source.startsWith(requestRoot)
            || !source.equals(file.toPath()) || !source.equals(source.toRealPath())
            || !Files.isRegularFile(source, LinkOption.NOFOLLOW_LINKS)
            || Files.size(source) != approvals.get(hash)) {
          throw new IOException("Private Guest image outside policy");
        }
        // The native loader reopens each component without following links, then verifies
        // the selected descriptor against this exact digest before reserving the image.
        if (expected != null) {
          System.arraycopy(hash.getBytes(StandardCharsets.US_ASCII), 0, expected, 0, 64);
        }
        return file.getPath();
      }
      throw new IOException("No installed Guest image matches content SHA256 " + hash);
    } catch (Exception e) {
      throw new UnsatisfiedLinkError("Guest image routing: " + e.getMessage());
    }
  }

  private static byte[] resolveNative(byte[] requested, byte[] expected) {
    return encodePath(resolve(decodePath(requested), expected));
  }

  private static boolean verifyNative(byte[] descriptor, byte[] expected) throws IOException {
    File file = new File(decodePath(descriptor));
    String hash = new String(expected, StandardCharsets.US_ASCII);
    Long size = approvals.get(hash);
    return size != null && file.isFile() && file.length() == size && hash.equals(sha256(file));
  }
}
