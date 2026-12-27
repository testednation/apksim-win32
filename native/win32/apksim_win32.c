// apksim.exe: Native Win32 CLI launcher for apksim on Windows (zero extra DLL dependencies).
// Locates the JDK, builds the Windows classpath, passes required Robolectric & apksim JVM flags,
// spawns java.exe dev.apksim.Main, and propagates exit codes and Ctrl+C cleanly.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <string.h>

typedef struct {
  wchar_t *data;
  size_t len;
  size_t cap;
} WBuf;

static void wb_init(WBuf *b) {
  b->cap = 4096;
  b->len = 0;
  b->data = (wchar_t *)malloc(b->cap * sizeof(wchar_t));
  if (b->data) b->data[0] = L'\0';
}

static void wb_grow(WBuf *b, size_t need) {
  if (b->len + need + 1 <= b->cap) return;
  while (b->len + need + 1 > b->cap) b->cap *= 2;
  b->data = (wchar_t *)realloc(b->data, b->cap * sizeof(wchar_t));
}

static void wb_append(WBuf *b, const wchar_t *s) {
  size_t n = wcslen(s);
  wb_grow(b, n);
  memcpy(b->data + b->len, s, (n + 1) * sizeof(wchar_t));
  b->len += n;
}

static void wb_append_char(WBuf *b, wchar_t c) {
  wb_grow(b, 1);
  b->data[b->len++] = c;
  b->data[b->len] = L'\0';
}

// Windows CreateProcess command-line quoting per CommandLineToArgvW rules.
static void wb_append_arg(WBuf *b, const wchar_t *arg) {
  if (b->len > 0) wb_append_char(b, L' ');
  int need_quote = (*arg == L'\0');
  for (const wchar_t *p = arg; *p; p++) {
    if (*p == L' ' || *p == L'\t' || *p == L'"') { need_quote = 1; break; }
  }
  if (!need_quote) {
    wb_append(b, arg);
    return;
  }
  wb_append_char(b, L'"');
  size_t bs = 0;
  for (const wchar_t *p = arg; *p; p++) {
    if (*p == L'\\') {
      bs++;
    } else if (*p == L'"') {
      for (size_t i = 0; i < bs * 2 + 1; i++) wb_append_char(b, L'\\');
      wb_append_char(b, L'"');
      bs = 0;
    } else {
      for (size_t i = 0; i < bs; i++) wb_append_char(b, L'\\');
      wb_append_char(b, *p);
      bs = 0;
    }
  }
  for (size_t i = 0; i < bs * 2; i++) wb_append_char(b, L'\\');
  wb_append_char(b, L'"');
}

static int file_exists(const wchar_t *path) {
  DWORD a = GetFileAttributesW(path);
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static void mkdirs(const wchar_t *path) {
  wchar_t tmp[MAX_PATH * 2];
  wcsncpy(tmp, path, MAX_PATH * 2 - 1);
  tmp[MAX_PATH * 2 - 1] = L'\0';
  for (wchar_t *p = tmp + 3; *p; p++) {
    if (*p == L'\\' || *p == L'/') {
      wchar_t saved = *p;
      *p = L'\0';
      CreateDirectoryW(tmp, NULL);
      *p = saved;
    }
  }
  CreateDirectoryW(tmp, NULL);
}

static int find_java(const wchar_t *root, const wchar_t *explicit_jdk, wchar_t *out, size_t out_cap) {
  wchar_t cand[MAX_PATH * 2];
  if (explicit_jdk && explicit_jdk[0]) {
    _snwprintf(cand, MAX_PATH * 2, L"%s\\bin\\java.exe", explicit_jdk);
    if (file_exists(cand)) { wcsncpy(out, cand, out_cap); return 1; }
    if (file_exists(explicit_jdk)) { wcsncpy(out, explicit_jdk, out_cap); return 1; }
  }
  wchar_t env[MAX_PATH * 2];
  if (GetEnvironmentVariableW(L"APKSIM_JDK", env, MAX_PATH * 2) > 0) {
    _snwprintf(cand, MAX_PATH * 2, L"%s\\bin\\java.exe", env);
    if (file_exists(cand)) { wcsncpy(out, cand, out_cap); return 1; }
  }
  const wchar_t *rel[] = {
    L"jre\\bin\\java.exe",
    L"jdk\\bin\\java.exe",
    L"work\\jdk-24-win\\bin\\java.exe",
    L"work\\jdk-24\\bin\\java.exe",
  };
  for (size_t i = 0; i < sizeof(rel) / sizeof(rel[0]); i++) {
    _snwprintf(cand, MAX_PATH * 2, L"%s\\%s", root, rel[i]);
    if (file_exists(cand)) { wcsncpy(out, cand, out_cap); return 1; }
  }
  if (GetEnvironmentVariableW(L"JAVA_HOME", env, MAX_PATH * 2) > 0) {
    _snwprintf(cand, MAX_PATH * 2, L"%s\\bin\\java.exe", env);
    if (file_exists(cand)) { wcsncpy(out, cand, out_cap); return 1; }
  }
  if (SearchPathW(NULL, L"java.exe", NULL, (DWORD)out_cap, out, NULL) > 0) {
    return 1;
  }
  return 0;
}

static void print_usage(void) {
  fwprintf(stderr,
      L"apksim (Win32 native) - Run Android APKs directly on Windows without an emulator or VM.\n\n"
      L"Usage:\n"
      L"  apksim.exe [options] <app.apk>\n\n"
      L"Options:\n"
      L"  --headless                 Run without opening a Win32 window\n"
      L"  --window MODE              Window mode: front (default), nofocus, background, minimized, hidden\n"
      L"  --device NAME              Device profile (phone, foldable, tablet, desktop, tv, pixel-10-pro-fold, ...)\n"
      L"  --activity NAME            Launch specific activity (PKG/.Act or .Act)\n"
      L"  --shot FILE                Save a PNG screenshot after first frame\n"
      L"  --exit-after-first-frame   Exit cleanly once first frame is drawn\n"
      L"  --timeout SECONDS          Exit after N seconds\n"
      L"  --scale FLOAT              Display scale factor\n"
      L"  --locale TAG               Device locale (e.g. en-US, ja-JP)\n"
      L"  --dark / --light           Force dark or light system theme\n"
      L"  --audio on|mute|off        Configure audio output (default: on)\n"
      L"  --gles on|off              Configure OpenGL ES / ANGLE\n"
      L"  --float-on-top             Keep simulator window above other windows\n"
      L"  --instrument TEST.APK      Run Android instrumentation tests\n"
      L"  -e KEY VALUE               Pass instrumentation argument\n"
      L"  --adb PORT                 Expose ADB server on localhost:PORT\n"
      L"  --control-port PORT        Expose control socket on localhost:PORT\n"
      L"  --fresh                    Start with a fresh app data directory\n"
      L"  --jvm ARG                  Pass extra argument directly to java.exe\n"
      L"  --jdk PATH                 Explicit JDK 22-24 home directory\n"
      L"  --version                  Show apksim version\n"
      L"  --help, -h                 Show this help\n");
}

static HANDLE g_child_process = NULL;

static BOOL WINAPI ctrl_handler(DWORD ctrl_type) {
  (void)ctrl_type;
  if (g_child_process) {
    TerminateProcess(g_child_process, 130);
  }
  return FALSE;
}

int main(void) {
  int argc = 0;
  LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!argv) return 2;

  // Locate installation root (directory containing apksim.exe)
  wchar_t exe_path[MAX_PATH * 2];
  GetModuleFileNameW(NULL, exe_path, MAX_PATH * 2);
  wchar_t root[MAX_PATH * 2];
  wcsncpy(root, exe_path, MAX_PATH * 2 - 1);
  root[MAX_PATH * 2 - 1] = L'\0';
  wchar_t *slash = wcsrchr(root, L'\\');
  if (slash) *slash = L'\0';

  // If apksim.exe sits in bin\, step up if work\apksim.jar is in parent
  wchar_t check_jar[MAX_PATH * 2];
  _snwprintf(check_jar, MAX_PATH * 2, L"%s\\work\\apksim.jar", root);
  if (!file_exists(check_jar)) {
    wchar_t *parent_slash = wcsrchr(root, L'\\');
    if (parent_slash) {
      *parent_slash = L'\0';
      _snwprintf(check_jar, MAX_PATH * 2, L"%s\\work\\apksim.jar", root);
      if (!file_exists(check_jar)) {
        *parent_slash = L'\\';
      }
    }
  }

  // Parse CLI arguments
  const wchar_t *apk = NULL;
  const wchar_t *explicit_jdk = NULL;
  int headless = 0;
  int is_test_run = 0;
  WBuf extra_jvm;
  wb_init(&extra_jvm);

  if (argc <= 1) {
    print_usage();
    LocalFree(argv);
    return 2;
  }

  for (int i = 1; i < argc; i++) {
    const wchar_t *a = argv[i];
    if (wcscmp(a, L"--help") == 0 || wcscmp(a, L"-h") == 0) {
      print_usage();
      LocalFree(argv);
      return 0;
    } else if (wcscmp(a, L"--version") == 0) {
      wchar_t ver_path[MAX_PATH * 2];
      _snwprintf(ver_path, MAX_PATH * 2, L"%s\\work\\release", root);
      FILE *vf = _wfopen(ver_path, L"rb");
      if (vf) {
        char buf[128] = {0};
        if (fgets(buf, sizeof(buf) - 1, vf)) printf("apksim %s (win32-x64)\n", buf);
        fclose(vf);
      } else {
        printf("apksim win32-x64 (dev)\n");
      }
      LocalFree(argv);
      return 0;
    } else if (wcscmp(a, L"--headless") == 0) {
      headless = 1;
      wb_append_arg(&extra_jvm, L"-Dapksim.headless=true");
    } else if (wcscmp(a, L"--window") == 0 && i + 1 < argc) {
      wchar_t p[256];
      _snwprintf(p, 256, L"-Dapksim.window=%s", argv[++i]);
      wb_append_arg(&extra_jvm, p);
    } else if (wcscmp(a, L"--device") == 0 && i + 1 < argc) {
      wchar_t p[256];
      _snwprintf(p, 256, L"-Dapksim.device=%s", argv[++i]);
      wb_append_arg(&extra_jvm, p);
    } else if (wcscmp(a, L"--activity") == 0 && i + 1 < argc) {
      wchar_t p[512];
      _snwprintf(p, 512, L"-Dapksim.activity=%s", argv[++i]);
      wb_append_arg(&extra_jvm, p);
    } else if (wcscmp(a, L"--shot") == 0 && i + 1 < argc) {
      wchar_t p[MAX_PATH * 2];
      _snwprintf(p, MAX_PATH * 2, L"-Dapksim.screenshot=%s", argv[++i]);
      wb_append_arg(&extra_jvm, p);
    } else if (wcscmp(a, L"--exit-after-first-frame") == 0) {
      wb_append_arg(&extra_jvm, L"-Dapksim.exitAfterFirstFrame=true");
    } else if (wcscmp(a, L"--snapshot") == 0) {
      wb_append_arg(&extra_jvm, L"-Dapksim.snapshot=true");
    } else if (wcscmp(a, L"--no-network") == 0) {
      wb_append_arg(&extra_jvm, L"-Dapksim.noNetwork=true");
    } else if (wcscmp(a, L"--timeout") == 0 && i + 1 < argc) {
      wchar_t p[128];
      _snwprintf(p, 128, L"-Dapksim.timeout=%s", argv[++i]);
      wb_append_arg(&extra_jvm, p);
    } else if (wcscmp(a, L"--scale") == 0 && i + 1 < argc) {
      wchar_t p[128];
      _snwprintf(p, 128, L"-Dapksim.scale=%s", argv[++i]);
      wb_append_arg(&extra_jvm, p);
    } else if (wcscmp(a, L"--locale") == 0 && i + 1 < argc) {
      wchar_t p[128];
      _snwprintf(p, 128, L"-Dapksim.locale=%s", argv[++i]);
      wb_append_arg(&extra_jvm, p);
    } else if (wcscmp(a, L"--appearance") == 0 && i + 1 < argc) {
      wchar_t p[128];
      _snwprintf(p, 128, L"-Dapksim.appearance=%s", argv[++i]);
      wb_append_arg(&extra_jvm, p);
    } else if (wcscmp(a, L"--dark") == 0) {
      wb_append_arg(&extra_jvm, L"-Dapksim.appearance=dark");
    } else if (wcscmp(a, L"--light") == 0) {
      wb_append_arg(&extra_jvm, L"-Dapksim.appearance=light");
    } else if (wcscmp(a, L"--audio") == 0 && i + 1 < argc) {
      wchar_t p[128];
      _snwprintf(p, 128, L"-Dapksim.audio=%s", argv[++i]);
      wb_append_arg(&extra_jvm, p);
    } else if (wcscmp(a, L"--gles") == 0 && i + 1 < argc) {
      const wchar_t *v = argv[++i];
      wb_append_arg(&extra_jvm, wcscmp(v, L"off") == 0 ? L"-Dapksim.gles=false" : L"-Dapksim.gles=true");
    } else if (wcscmp(a, L"--float-on-top") == 0) {
      wb_append_arg(&extra_jvm, L"-Dapksim.floatOnTop=true");
    } else if (wcscmp(a, L"--fresh") == 0) {
      wb_append_arg(&extra_jvm, L"-Dapksim.fresh=true");
    } else if (wcscmp(a, L"--adb") == 0 && i + 1 < argc) {
      wchar_t p[128];
      _snwprintf(p, 128, L"-Dapksim.adb=%s", argv[++i]);
      wb_append_arg(&extra_jvm, p);
    } else if ((wcscmp(a, L"--control") == 0 || wcscmp(a, L"--control-port") == 0) && i + 1 < argc) {
      wchar_t p[128];
      _snwprintf(p, 128, L"-Dapksim.control=%s", argv[++i]);
      wb_append_arg(&extra_jvm, p);
    } else if (wcscmp(a, L"--instrument") == 0 && i + 1 < argc) {
      is_test_run = 1;
      wchar_t p[MAX_PATH * 2];
      _snwprintf(p, MAX_PATH * 2, L"-Dapksim.instrument=%s", argv[++i]);
      wb_append_arg(&extra_jvm, p);
    } else if (wcscmp(a, L"-e") == 0 && i + 2 < argc) {
      wchar_t p[1024];
      _snwprintf(p, 1024, L"-Dapksim.arg.%s=%s", argv[i + 1], argv[i + 2]);
      i += 2;
      wb_append_arg(&extra_jvm, p);
    } else if (wcscmp(a, L"--jvm") == 0 && i + 1 < argc) {
      wb_append_arg(&extra_jvm, argv[++i]);
    } else if (wcscmp(a, L"--jdk") == 0 && i + 1 < argc) {
      explicit_jdk = argv[++i];
    } else if (a[0] == L'-') {
      fwprintf(stderr, L"apksim: unknown option: %s (try --help)\n", a);
      LocalFree(argv);
      return 2;
    } else {
      apk = a;
    }
  }

  if (!apk) {
    fwprintf(stderr, L"apksim: missing <app.apk> argument (try --help)\n");
    LocalFree(argv);
    return 2;
  }
  (void)headless;

  wchar_t java_exe[MAX_PATH * 2];
  if (!find_java(root, explicit_jdk, java_exe, MAX_PATH * 2)) {
    fwprintf(stderr, L"apksim: Java 22-24 not found. Set JAVA_HOME or APKSIM_JDK, or pass --jdk <dir>.\n");
    LocalFree(argv);
    return 2;
  }

  // Determine STATE directory: APKSIM_HOME, else %LOCALAPPDATA%\apksim for releases, else <root>\work
  wchar_t state[MAX_PATH * 2];
  wchar_t rel_mark[MAX_PATH * 2];
  _snwprintf(rel_mark, MAX_PATH * 2, L"%s\\work\\release", root);
  if (GetEnvironmentVariableW(L"APKSIM_HOME", state, MAX_PATH * 2) == 0) {
    if (file_exists(rel_mark)) {
      wchar_t local_app[MAX_PATH * 2];
      if (GetEnvironmentVariableW(L"LOCALAPPDATA", local_app, MAX_PATH * 2) > 0) {
        _snwprintf(state, MAX_PATH * 2, L"%s\\apksim", local_app);
      } else {
        _snwprintf(state, MAX_PATH * 2, L"%s\\work", root);
      }
    } else {
      _snwprintf(state, MAX_PATH * 2, L"%s\\work", root);
    }
  }

  wchar_t tmp_dir[MAX_PATH * 2];
  wchar_t cache_dir[MAX_PATH * 2];
  wchar_t runtime_dir[MAX_PATH * 2];
  wchar_t libs_dir[MAX_PATH * 2];
  _snwprintf(tmp_dir, MAX_PATH * 2, L"%s\\tmp\\%lu", state, (unsigned long)GetCurrentProcessId());
  _snwprintf(cache_dir, MAX_PATH * 2, L"%s\\cache", state);
  _snwprintf(runtime_dir, MAX_PATH * 2, L"%s\\work\\runtime", root);
  _snwprintf(libs_dir, MAX_PATH * 2, L"%s\\work\\runtime\\lib", root);
  mkdirs(tmp_dir);
  mkdirs(cache_dir);

  // Build classpath: work\apksim.jar;work\runtime\android-all-flat.jar;work\runtime\lib\*.jar
  WBuf cp;
  wb_init(&cp);
  wchar_t jar_path[MAX_PATH * 2];
  _snwprintf(jar_path, MAX_PATH * 2, L"%s\\work\\apksim.jar", root);
  wb_append(&cp, jar_path);

  wchar_t flat_jar[MAX_PATH * 2];
  _snwprintf(flat_jar, MAX_PATH * 2, L"%s\\android-all-flat.jar", runtime_dir);
  if (file_exists(flat_jar)) {
    wb_append_char(&cp, L';');
    wb_append(&cp, flat_jar);
  }

  wchar_t glob[MAX_PATH * 2];
  _snwprintf(glob, MAX_PATH * 2, L"%s\\*.jar", libs_dir);
  WIN32_FIND_DATAW fd;
  HANDLE hf = FindFirstFileW(glob, &fd);
  if (hf != INVALID_HANDLE_VALUE) {
    do {
      if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        // Skip nativeruntime-dist-compat if already unpacked (matches Docker/Mac launcher)
        if (wcsncmp(fd.cFileName, L"nativeruntime-dist-", 19) == 0) continue;
        wb_append_char(&cp, L';');
        wb_append(&cp, libs_dir);
        wb_append_char(&cp, L'\\');
        wb_append(&cp, fd.cFileName);
      }
    } while (FindNextFileW(hf, &fd));
    FindClose(hf);
  }

  // Ensure work\runtime is on PATH so dependent DLLs load cleanly
  wchar_t old_path[32768];
  DWORD plen = GetEnvironmentVariableW(L"PATH", old_path, 32768);
  WBuf new_path;
  wb_init(&new_path);
  wb_append(&new_path, runtime_dir);
  if (plen > 0 && plen < 32768) {
    wb_append_char(&new_path, L';');
    wb_append(&new_path, old_path);
  }
  SetEnvironmentVariableW(L"PATH", new_path.data);

  // Build java.exe command line
  WBuf cmd;
  wb_init(&cmd);
  wb_append_arg(&cmd, java_exe);

  const wchar_t *base_flags[] = {
    L"-XX:+UnlockDiagnosticVMOptions",
    L"-XX:+UseSerialGC",
    L"-XX:+UseCompressedOops",
    L"-Xmn24m",
    L"-Xms40m",
    L"-XX:SurvivorRatio=4",
    L"-XX:MaxHeapFreeRatio=25",
    L"-XX:MinHeapFreeRatio=10",
    L"-XX:MetaspaceSize=64m",
    L"-XX:MarkSweepAlwaysCompactCount=1",
    L"-XX:SoftRefLRUPolicyMSPerMB=0",
    L"-XX:-ResizeTLAB",
    L"-XX:TLABSize=64k",
    L"-Xss2m",
    L"-XX:-BytecodeVerificationRemote",
    L"--add-opens=java.base/java.lang=ALL-UNNAMED",
    L"--add-opens=java.base/java.lang.reflect=ALL-UNNAMED",
    L"--add-opens=java.base/java.io=ALL-UNNAMED",
    L"--add-opens=java.base/java.net=ALL-UNNAMED",
    L"--add-opens=java.base/java.util=ALL-UNNAMED",
    L"--add-opens=java.base/java.nio=ALL-UNNAMED",
    L"--add-exports=java.base/jdk.internal.access=ALL-UNNAMED",
    L"--add-opens=java.base/jdk.internal.access=ALL-UNNAMED",
    L"--add-opens=java.base/jdk.internal.loader=ALL-UNNAMED",
    L"--add-opens=java.base/sun.nio.ch=ALL-UNNAMED",
    L"--add-opens=java.base/sun.net.www.protocol.jar=ALL-UNNAMED",
    L"--add-exports=java.base/sun.nio=ALL-UNNAMED",
    L"--add-opens=java.base/sun.util.calendar=ALL-UNNAMED",
    L"--add-opens=java.base/java.time=ALL-UNNAMED",
    L"--enable-native-access=ALL-UNNAMED",
    L"-Drobolectric.offline=true",
    L"-Drobolectric.enabledSdks=37",
    L"-Drobolectric.pixelCopyRenderMode=hardware",
  };
  for (size_t i = 0; i < sizeof(base_flags) / sizeof(base_flags[0]); i++) {
    wb_append_arg(&cmd, base_flags[i]);
  }
  if (!is_test_run) {
    wb_append_arg(&cmd, L"-Dapksim.singleShadowMap=true");
  } else {
    wb_append_arg(&cmd, L"-XX:+EnableDynamicAgentLoading");
    wb_append_arg(&cmd, L"-Dapksim.quickExit=false");
  }

  wchar_t prop[MAX_PATH * 2 + 64];
  _snwprintf(prop, MAX_PATH * 2 + 64, L"-Drobolectric.dependency.dir=%s", libs_dir);
  wb_append_arg(&cmd, prop);
  _snwprintf(prop, MAX_PATH * 2 + 64, L"-Djava.io.tmpdir=%s", tmp_dir);
  wb_append_arg(&cmd, prop);
  _snwprintf(prop, MAX_PATH * 2 + 64, L"-Dapksim.root=%s", root);
  wb_append_arg(&cmd, prop);
  _snwprintf(prop, MAX_PATH * 2 + 64, L"-Dapksim.cacheRoot=%s", cache_dir);
  wb_append_arg(&cmd, prop);
  _snwprintf(prop, MAX_PATH * 2 + 64, L"-Dapksim.runtime=%s", runtime_dir);
  wb_append_arg(&cmd, prop);

  if (extra_jvm.len > 0) {
    wb_append_char(&cmd, L' ');
    wb_append(&cmd, extra_jvm.data);
  }

  wb_append_arg(&cmd, L"-cp");
  wb_append_arg(&cmd, cp.data);
  wb_append_arg(&cmd, L"dev.apksim.Main");
  wb_append_arg(&cmd, apk);

  SetConsoleCtrlHandler(ctrl_handler, TRUE);

  STARTUPINFOW si;
  PROCESS_INFORMATION pi;
  memset(&si, 0, sizeof(si));
  si.cb = sizeof(si);
  memset(&pi, 0, sizeof(pi));

  if (!CreateProcessW(NULL, cmd.data, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
    fwprintf(stderr, L"apksim: failed to launch %s (error %lu)\n", java_exe, (unsigned long)GetLastError());
    LocalFree(argv);
    return 1;
  }
  g_child_process = pi.hProcess;
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD exit_code = 1;
  GetExitCodeProcess(pi.hProcess, &exit_code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  LocalFree(argv);
  return (int)exit_code;
}
