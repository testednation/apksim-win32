// dev.apksim.HeapTrim + Footprint native backend for Windows (Win32).
// Compiles cleanly with x86_64-w64-mingw32-gcc against standard Windows system DLLs only.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <malloc.h>
#include <stdint.h>
#include <string.h>
#include <jni.h>

JNIEXPORT jlong JNICALL Java_dev_apksim_HeapTrim_nativeInit(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  // HotSpot symbol-based SerialGC eden/old scraping is macOS/Linux ELF-specific;
  // Windows uses _heapmin / SetProcessWorkingSetSize via nativeMallocTrim instead.
  return -1;
}

JNIEXPORT void JNICALL Java_dev_apksim_HeapTrim_nativeArm(JNIEnv *env, jclass cls, jboolean on) {
  (void)env;
  (void)cls;
  (void)on;
}

JNIEXPORT jlong JNICALL Java_dev_apksim_HeapTrim_nativeCollections(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  return 0;
}

JNIEXPORT void JNICALL Java_dev_apksim_HeapTrim_nativeFilling(JNIEnv *env, jclass cls, jboolean start) {
  (void)env;
  (void)cls;
  (void)start;
}

JNIEXPORT jlong JNICALL Java_dev_apksim_HeapTrim_nativeEdenBytes(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  return 0;
}

JNIEXPORT void JNICALL Java_dev_apksim_HeapTrim_nativeMallocTrim(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  _heapmin();
  SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

JNIEXPORT void JNICALL Java_dev_apksim_HeapTrim_nativeReleaseRefBase(JNIEnv *env, jclass cls, jlong ptr) {
  (void)env;
  (void)cls;
  if (!ptr) return;
  typedef void (*dec_fn)(const void *, const void *);
  static volatile int resolved = 0;
  static dec_fn cached = NULL;
  if (!resolved) {
    HMODULE mod = GetModuleHandleA("libandroid_runtime.dll");
    if (!mod) mod = GetModuleHandleA("robolectric-nativeruntime.dll");
    if (mod) {
      // MSVC and Itanium manglings for android::RefBase::decStrong(const void*) const
      FARPROC sym = GetProcAddress(mod, "?decStrong@RefBase@android@@QEBAXPEBX@Z");
      if (!sym) sym = GetProcAddress(mod, "_ZNK7android7RefBase9decStrongEPKv");
      cached = (dec_fn)(void *)sym;
    }
    resolved = 1;
  }
  if (cached) cached((const void *)(uintptr_t)ptr, NULL);
}

JNIEXPORT jlong JNICALL Java_dev_apksim_HeapTrim_nativePhysFootprint(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  PROCESS_MEMORY_COUNTERS_EX pmc;
  memset(&pmc, 0, sizeof(pmc));
  pmc.cb = sizeof(pmc);
  if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof(pmc))) {
    return (jlong)(pmc.PrivateUsage ? pmc.PrivateUsage : pmc.WorkingSetSize);
  }
  return -1;
}

JNIEXPORT jint JNICALL Java_dev_apksim_HeapTrim_nativeSysctlInt(JNIEnv *env, jclass cls, jstring jname) {
  (void)cls;
  if (!jname) return -1;
  const char *name = (*env)->GetStringUTFChars(env, jname, NULL);
  if (!name) return -1;
  jint out = -1;
  if (strcmp(name, "win.avail_percent") == 0) {
    MEMORYSTATUSEX ms;
    memset(&ms, 0, sizeof(ms));
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 0) {
      out = (jint)((ms.ullAvailPhys * 100ULL) / ms.ullTotalPhys);
    }
  } else if (strcmp(name, "win.is_wine") == 0) {
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    out = (ntdll && GetProcAddress(ntdll, "wine_get_version") != NULL) ? 1 : 0;
  }
  (*env)->ReleaseStringUTFChars(env, jname, name);
  return out;
}

JNIEXPORT jint JNICALL Java_dev_apksim_HeapTrim_nativeCopyfileClone(JNIEnv *env, jclass cls, jstring jfrom, jstring jto) {
  (void)env;
  (void)cls;
  (void)jfrom;
  (void)jto;
  return -1;
}
