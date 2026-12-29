package dev.apksim;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.attribute.PosixFilePermissions;

/**
 * The machine apksim runs on. On macOS and Windows it has a native host window and sound output;
 * on Linux (containers, CI) it runs headless, with shaders on the CPU.
 */
public final class HostOs {
  public static final boolean MAC = System.getProperty("os.name", "").startsWith("Mac");
  public static final boolean WINDOWS = System.getProperty("os.name", "").startsWith("Windows");
  public static final boolean HAS_WINDOW = MAC || WINDOWS;
  private static final boolean X86_64 = System.getProperty("os.arch", "").matches("amd64|x86_64");

  private HostOs() {}

  private static volatile Boolean wineCached;

  /** True only when running under Wine (ntdll!wine_get_version); always false on real Windows 10/11. */
  public static boolean isWine() {
    if (!WINDOWS) return false;
    Boolean w = wineCached;
    if (w == null) {
      w = HeapTrim.sysctlInt("win.is_wine") == 1;
      wineCached = w;
    }
    return w;
  }

  /** One of apksim's own native libraries, by base name ("libelfloader", "libsimwindow"). */
  public static Path runtimeLib(String baseName) {
    String ext = WINDOWS ? ".dll" : MAC ? ".dylib" : ".so";
    return Path.of(System.getProperty("apksim.runtime"), baseName + ext);
  }

  /** Host null device (NUL on Windows, /dev/null on POSIX). */
  public static File nullDevice() {
    return new File(WINDOWS ? "NUL" : "/dev/null");
  }

  /** Creates a private file (mode 0600 on POSIX, default ACL on Windows). */
  public static Path createPrivateFile(Path p) throws IOException {
    if (WINDOWS) return Files.createFile(p);
    try {
      return Files.createFile(p, PosixFilePermissions.asFileAttribute(PosixFilePermissions.fromString("rw-------")));
    } catch (UnsupportedOperationException e) {
      return Files.createFile(p);
    }
  }

  /** Sets POSIX file permissions on POSIX hosts; no-op on Windows. */
  public static void setPosixMode(Path p, String mode) throws IOException {
    if (WINDOWS) return;
    try {
      Files.setPosixFilePermissions(p, PosixFilePermissions.fromString(mode));
    } catch (UnsupportedOperationException ignored) {
    }
  }

  /** The APK's native code directory that matches this CPU. */
  static String apkAbi() {
    return X86_64 ? "x86_64" : "arm64-v8a";
  }
}
