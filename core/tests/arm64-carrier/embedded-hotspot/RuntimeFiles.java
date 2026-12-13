package dev.glibcworker.dualvm;

import android.content.Context;
import android.os.Build;
import android.system.Os;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;

/** App-private data layout used by the embedded JRE fixtures. */
public final class RuntimeFiles {
  private RuntimeFiles() {}

  public static void extract(Context context, String path) throws Exception {
    extract(context, path, new File(context.getFilesDir(), path));
  }

  private static void extract(Context context, String path, File destination) throws Exception {
    String[] children = context.getAssets().list(path);
    if (children != null && children.length > 0) {
      Files.createDirectories(destination.toPath());
      for (String child : children) {
        extract(context, path + "/" + child, new File(destination, child));
      }
      return;
    }
    try (InputStream in = context.getAssets().open(path);
        FileOutputStream out = new FileOutputStream(destination)) {
      byte[] buffer = new byte[65536];
      int size;
      while ((size = in.read(buffer)) != -1) {
        out.write(buffer, 0, size);
      }
    }
  }

  public static void link(String directory, String name, String target) throws Exception {
    File file = new File(directory, name);
    Files.createDirectories(file.getParentFile().toPath());
    Files.deleteIfExists(file.toPath());
    Os.symlink(target, file.toString());
  }

  private static void installVm(Context context, File vm) throws Exception {
    Path parent = vm.getParentFile().toPath();
    Files.createDirectories(parent);
    Path copy = Files.createTempFile(parent, "libjvm-", ".so");
    try (InputStream in = context.getAssets().open("private-jvm/libjvm.so")) {
      Files.copy(in, copy, StandardCopyOption.REPLACE_EXISTING);
      if (!copy.toFile().setReadOnly()) {
        throw new IllegalStateException("Unable to seal the extracted libjvm.so");
      }
      Files.move(
          copy, vm.toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
    } finally {
      Files.deleteIfExists(copy);
    }
  }

  public static void prepareJre(Context context) throws Exception {
    // An APK upgrade keeps app files. HotSpot rejects a modular runtime
    // containing the previous Java 8 installation's lib/ext directory.
    String[] libraries = context.getAssets().list("jre/lib");
    boolean legacy = libraries != null && java.util.Arrays.asList(libraries).contains("rt.jar");
    File root = new File(context.getFilesDir(), legacy ? "jre8" : "jre-modular");
    extract(context, "jre", root);
    String home = root.toString();
    String lib = context.getApplicationInfo().nativeLibraryDir;
    String boot = "lib/";
    if (legacy) {
      switch (Build.SUPPORTED_ABIS[0]) {
        case "arm64-v8a":
          boot = "lib/aarch64/";
          break;
        case "x86_64":
          boot = "lib/amd64/";
          break;
        default:
          throw new IllegalStateException("Unsupported Java 8 ABI " + Build.SUPPORTED_ABIS[0]);
      }
    }
    File privateVm = new File(home, boot + "server/libjvm.so");
    String[] privateLibraries = context.getAssets().list("private-jvm");
    boolean packagedVm = privateLibraries != null && privateLibraries.length == 1
        && "libjvm.so".equals(privateLibraries[0]);
    if (packagedVm) {
      installVm(context, privateVm);
    }
    for (String name :
        new String[] {"jvm", "java", "verify", "net", "nio", "extnet", "zip", "jimage"}) {
      if ((packagedVm && "jvm".equals(name))
          || (legacy && ("extnet".equals(name) || "jimage".equals(name)))) {
        continue;
      }
      String file = "lib" + name + ".so";
      link(home, boot + ("jvm".equals(name) ? "server/" : "") + file, lib + "/" + file);
    }

    if (packagedVm) {
      Os.setenv("JAVA_HOME", home, true);
    }
    Os.setenv("GW_JAVA_HOME", home, true);
    Os.setenv("GW_JAVA_BOOT_LIB", lib, true);
    Os.setenv("GW_JVM_LIB", packagedVm ? privateVm.toString() : lib + "/libjvm.so", true);
  }

  public static String guestAliases(Context context) throws Exception {
    String dir = new File(context.getFilesDir(), "guest").toString();
    String lib = context.getApplicationInfo().nativeLibraryDir;
    link(dir, "libc.so.6", lib + "/libtrial_libc.so");
    link(dir, "libm.so.6", lib + "/libtrial_m.so");
    String abi = Build.SUPPORTED_ABIS[0];
    if (abi.equals("arm64-v8a")) {
      link(dir, "ld-linux-aarch64.so.1", lib + "/libtrial_loader.so");
    } else if (abi.equals("x86_64")) {
      link(dir, "ld-linux-x86-64.so.2", lib + "/libtrial_loader.so");
    } else {
      throw new IllegalStateException("Unsupported Guest ABI " + abi);
    }
    return dir;
  }
}
