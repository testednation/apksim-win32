#!/usr/bin/env bash
# Stages a self-contained Windows x64 distribution (with trimmed Temurin 24 JRE via jlink),
# builds the portable ZIP + SHA256SUMS, and compiles the Inno Setup 6 installer (.exe) via Wine.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

VERSION="${APKSIM_WIN32_VERSION:-0.105.1-win32}"
LINUX_JDK="${APKSIM_JDK:-$ROOT/work/jdk-24-linux}"
WIN_JDK="${APKSIM_WIN_JDK:-$ROOT/work/jdk-24-win}"
STAGE="$ROOT/work/dist-win32"
OUT="$ROOT/work/installer"

rm -rf "$STAGE" "$OUT"
mkdir -p "$STAGE/work/runtime/lib" "$STAGE/work/runtime/icu" "$OUT"

echo "==> Staging Win32 runtime files into $STAGE"
cp -f "$ROOT/apksim.exe" "$STAGE/"
cp -f "$ROOT/LICENSE" "$ROOT/NOTICE" "$ROOT/THIRD-PARTY-NOTICES.md" "$STAGE/"
printf '%s\n' "$VERSION" > "$STAGE/work/release"
cp -f "$ROOT/work/apksim.jar" "$STAGE/work/"
cp -f "$ROOT/work/runtime/android-all-flat.jar" "$STAGE/work/runtime/"

# Copy runtime libs (excluding nativeruntime-dist-compat since its Windows DLL is unpacked,
# and stripping duplicate .class / non-Windows natives from android-all-instrumented)
for J in "$ROOT"/work/runtime/lib/*.jar; do
  base="$(basename "$J")"
  [[ "$base" == nativeruntime-dist-* ]] && continue
  cp -f "$J" "$STAGE/work/runtime/lib/$base"
done
ALL_STAGE="$(ls "$STAGE"/work/runtime/lib/android-all-instrumented-*.jar | sort -V | tail -1)"
zip -q -d "$ALL_STAGE" 'native/*' 'fonts/*' 'icu/*' 'hyphen-data/*' '*.class' 2>/dev/null || true

# Copy unpacked Windows native runtime DLLs, fonts, hyphen-data, ICU
cp -f "$ROOT/work/runtime/libandroid_runtime.dll" \
      "$ROOT/work/runtime/robolectric-nativeruntime.dll" \
      "$ROOT/work/runtime/libsimwindow.dll" \
      "$ROOT/work/runtime/libheaptrim.dll" \
      "$ROOT/work/runtime/libsimaudio.dll" \
      "$ROOT/work/runtime/libwebview.dll" \
      "$STAGE/work/runtime/"
cp -a "$ROOT/work/runtime/fonts" "$STAGE/work/runtime/"
cp -a "$ROOT/work/runtime/hyphen-data" "$STAGE/work/runtime/"
cp -f "$ROOT/work/runtime/icu/icudt.dat" "$STAGE/work/runtime/icu/"

echo "==> Staging Windows x64 Temurin 24 JRE"
WIN_JRE="${APKSIM_WIN_JRE:-$ROOT/work/jre-24-win}"
JLINK_MODULES="java.base,java.desktop,java.instrument,java.logging,java.management,java.naming,java.net.http,java.prefs,java.security.jgss,java.security.sasl,java.sql,java.xml,jdk.crypto.cryptoki,jdk.crypto.ec,jdk.crypto.mscapi,jdk.httpserver,jdk.jdwp.agent,jdk.management,jdk.unsupported,jdk.zipfs"
if [ -d "$WIN_JRE" ]; then
  cp -a "$WIN_JRE" "$STAGE/jre"
elif [ -d "$WIN_JDK/jmods" ]; then
  "$LINUX_JDK/bin/jlink" \
    --module-path "$WIN_JDK/jmods" \
    --add-modules "$JLINK_MODULES" \
    --strip-debug --no-header-files --no-man-pages \
    --output "$STAGE/jre"
else
  echo "ERROR: Neither $WIN_JRE nor $WIN_JDK/jmods found" >&2
  exit 1
fi

echo "==> Creating portable ZIP"
(cd "$ROOT/work" && zip -q -r "$OUT/apksim-$VERSION-x64-portable.zip" dist-win32)

echo "==> Compiling Inno Setup installer"
export WINEPREFIX="$ROOT/work/wineprefix"
export WINEDEBUG=-all
if [ -f "$WINEPREFIX/drive_c/inno7/ISCC.exe" ]; then
  ISCC='C:\inno7\ISCC.exe'
elif [ -f "$WINEPREFIX/drive_c/inno6/ISCC.exe" ]; then
  ISCC='C:\inno6\ISCC.exe'
else
  ISCC="$ROOT/work/inno/ISCC.exe"
fi
wine "$ISCC" \
  "/DAppVersion=$VERSION" \
  "packaging/windows/apksim.iss"

echo "==> Generating SHA256SUMS"
(cd "$OUT" && sha256sum apksim-*.exe apksim-*.zip > SHA256SUMS.txt)
ls -lh "$OUT"
cat "$OUT/SHA256SUMS.txt"
