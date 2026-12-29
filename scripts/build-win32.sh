#!/usr/bin/env bash
# Cross-compiles apksim for native Windows x64 (Win32):
#   1. Builds work/apksim.jar, relocated work/runtime/lib/*.jar, and work/runtime/android-all-flat.jar
#   2. Unpacks Windows x86_64 Robolectric native runtime DLLs (libandroid_runtime.dll, robolectric-nativeruntime.dll),
#      fonts, hyphen-data, and ICU data into work/runtime/
#   3. Cross-compiles native Win32 DLLs (libsimwindow.dll, libheaptrim.dll, libsimaudio.dll) and apksim.exe
#      using x86_64-w64-mingw32-gcc with zero non-system DLL dependencies.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

LINUX_JDK="${APKSIM_JDK:-$ROOT/work/jdk-24-linux}"
WIN_JDK="${APKSIM_WIN_JDK:-$ROOT/work/jdk-24-win}"
CC="${MINGW_CC:-x86_64-w64-mingw32-gcc}"

[[ -x "$LINUX_JDK/bin/javac" ]] || { echo "build-win32.sh: Linux JDK 24 missing at $LINUX_JDK" >&2; exit 1; }
[[ -f "$WIN_JDK/include/win32/jni_md.h" ]] || { echo "build-win32.sh: Windows JDK headers missing at $WIN_JDK/include/win32" >&2; exit 1; }
command -v "$CC" >/dev/null 2>&1 || { echo "build-win32.sh: $CC not found (install mingw-w64)" >&2; exit 1; }

echo "==> Building Java runtime (apksim.jar + android-all-flat.jar)"
APKSIM_JDK="$LINUX_JDK" bash scripts/build.sh

echo "==> Unpacking Windows x86_64 Robolectric native DLLs, fonts, hyphen-data, ICU"
mkdir -p "$ROOT/work/runtime/icu"
ALL_JAR="$(ls "$ROOT"/work/runtime/lib/android-all-instrumented-*.jar | sort -V | tail -1)"
DIST_JAR="$(ls "$ROOT"/work/runtime/lib/nativeruntime-dist-compat-*.jar | sort -V | tail -1)"

for JAR in "$ALL_JAR" "$DIST_JAR"; do
  unzip -q -o "$JAR" 'fonts/*' 'hyphen-data/*' -d "$ROOT/work/runtime" 2>/dev/null || true
  unzip -q -o -j "$JAR" 'native/windows/x86_64/*' -d "$ROOT/work/runtime" 2>/dev/null || true
done

ICU_ENTRY="$(unzip -l "$ALL_JAR" | awk '{print $4}' | grep '^icu/icudt' | head -1)"
if [[ -n "$ICU_ENTRY" ]]; then
  unzip -q -o -p "$ALL_JAR" "$ICU_ENTRY" > "$ROOT/work/runtime/icu/icudt.dat"
fi

test -f "$ROOT/work/runtime/libandroid_runtime.dll" || { echo "missing libandroid_runtime.dll" >&2; exit 1; }
test -f "$ROOT/work/runtime/robolectric-nativeruntime.dll" || { echo "missing robolectric-nativeruntime.dll" >&2; exit 1; }

JNI_INC="-I$WIN_JDK/include -I$WIN_JDK/include/win32"
COMMON_CFLAGS="-O2 -Wall -Wextra -Wno-unused-parameter -static-libgcc -D_WIN32_WINNT=0x0A00"

echo "==> Compiling work/runtime/libsimwindow.dll"
"$CC" $COMMON_CFLAGS $JNI_INC -shared \
  -o "$ROOT/work/runtime/libsimwindow.dll" \
  "$ROOT/native/win32/simwindow_win32.c" \
  -lgdi32 -luser32 -lcomdlg32 -lshell32 -lm

echo "==> Compiling work/runtime/libheaptrim.dll"
"$CC" $COMMON_CFLAGS $JNI_INC -shared \
  -o "$ROOT/work/runtime/libheaptrim.dll" \
  "$ROOT/native/win32/heaptrim_win32.c" \
  -lpsapi

echo "==> Compiling work/runtime/libsimaudio.dll"
"$CC" $COMMON_CFLAGS $JNI_INC -shared \
  -o "$ROOT/work/runtime/libsimaudio.dll" \
  "$ROOT/native/win32/simaudio_win32.c" \
  -lwinmm

WV2_INC="$ROOT/work/webview2-sdk/build/native/include"
if [[ ! -f "$WV2_INC/WebView2.h" ]]; then
  echo "==> Downloading Microsoft.Web.WebView2 SDK header (WebView2.h)"
  mkdir -p "$ROOT/work/webview2-sdk"
  curl -fsSL -L "https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/1.0.2903.40" -o "$ROOT/work/webview2-sdk/webview2.nupkg"
  unzip -q -o "$ROOT/work/webview2-sdk/webview2.nupkg" 'build/native/include/WebView2.h' -d "$ROOT/work/webview2-sdk"
  rm -f "$ROOT/work/webview2-sdk/webview2.nupkg"
fi

echo "==> Compiling work/runtime/libwebview.dll"
"$CC" $COMMON_CFLAGS $JNI_INC -I"$ROOT/native/win32" -isystem "$WV2_INC" -shared \
  -o "$ROOT/work/runtime/libwebview.dll" \
  "$ROOT/native/win32/webview_win32.c" \
  -lole32 -lshlwapi -lwindowscodecs -lwinhttp -lgdi32 -luser32 -ladvapi32 -luuid

echo "==> Compiling apksim.exe"
"$CC" $COMMON_CFLAGS -mconsole \
  -o "$ROOT/apksim.exe" \
  "$ROOT/native/win32/apksim_win32.c" \
  -lshell32

echo "==> Build outputs:"
ls -lh "$ROOT/apksim.exe" \
  "$ROOT/work/apksim.jar" \
  "$ROOT/work/runtime/android-all-flat.jar" \
  "$ROOT/work/runtime/libsimwindow.dll" \
  "$ROOT/work/runtime/libheaptrim.dll" \
  "$ROOT/work/runtime/libsimaudio.dll" \
  "$ROOT/work/runtime/libwebview.dll" \
  "$ROOT/work/runtime/libandroid_runtime.dll" \
  "$ROOT/work/runtime/robolectric-nativeruntime.dll"
