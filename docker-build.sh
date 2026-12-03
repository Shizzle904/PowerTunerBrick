#!/bin/bash
set -euo pipefail
cd /work

APP_NAME="${APP_NAME:-powertuner}"
PKG_DIR_NAME="${PKG_DIR_NAME:-PowerTuner}"
STATUS_FILE="/work/build_status.json"
rm -f "$STATUS_FILE"

BUILD_RC=1
ARCH_INFO=""
NEEDED_INFO=""
GLIBC_MAX=""

finish() {
  local rc=$?
  if [ "$BUILD_RC" -eq 0 ] && [ "$rc" -ne 0 ]; then
    BUILD_RC=$rc
  fi
  cat > "${STATUS_FILE}.tmp" <<EOF
{
  "exit_code": $BUILD_RC,
  "arch": "$(printf '%s' "$ARCH_INFO" | tr '"' "'")",
  "needed": "$(printf '%s' "$NEEDED_INFO" | tr '\n' ' ' | tr '"' "'")",
  "glibc": "$(printf '%s' "$GLIBC_MAX" | tr '\n' ' ' | tr '"' "'")"
}
EOF
  mv -f "${STATUS_FILE}.tmp" "$STATUS_FILE"
}
trap finish EXIT

CROSS_COMPILE="${CROSS_COMPILE:-$(ls /opt/*/bin/*-gcc 2>/dev/null | head -n1 | sed 's/gcc$//')}"
[ -n "$CROSS_COMPILE" ] || { echo "ERROR: No aarch64 cross compiler found in /opt"; exit 1; }
CC="${CROSS_COMPILE}gcc"
READELF="${CROSS_COMPILE}readelf"
SYSROOT="$($CC -print-sysroot)"
echo "Using CC=$CC"
echo "Using SYSROOT=$SYSROOT"

EXTRA_CFLAGS=""
if [ ! -f "$SYSROOT/usr/include/SDL2/SDL_ttf.h" ]; then
  SDL_HDR_DIR="$(dirname "$(find /opt "$SYSROOT" -name SDL_ttf.h 2>/dev/null | head -n1)")"
  if [ -n "$SDL_HDR_DIR" ] && [ "$SDL_HDR_DIR" != "." ]; then
    EXTRA_CFLAGS="-I$SDL_HDR_DIR"
    echo "Detected extra SDL include: $SDL_HDR_DIR"
  fi
fi

make clean
make APP_NAME="$APP_NAME" CROSS_COMPILE="$CROSS_COMPILE" SYSROOT="$SYSROOT" EXTRA_CFLAGS="$EXTRA_CFLAGS" "$APP_NAME"
BUILD_RC=0

echo "=== Binary inspection ==="
ARCH_INFO="$(file "$APP_NAME" 2>/dev/null || true)"
echo "file $APP_NAME: $ARCH_INFO"
NEEDED_INFO="$($READELF -d "$APP_NAME" 2>/dev/null | grep NEEDED || true)"
echo "$NEEDED_INFO"
echo "=== Max GLIBC symbol versions (must be <= GLIBC_2.27) ==="
GLIBC_MAX="$($READELF -V "$APP_NAME" 2>/dev/null | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sort -uV || true)"
echo "$GLIBC_MAX"

echo "=== Packaging dist/${PKG_DIR_NAME} ==="
OUT_DIR="/work/dist/${PKG_DIR_NAME}"
rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"
cp "/work/${APP_NAME}" "$OUT_DIR/${APP_NAME}"
cp /work/pkg/launch.sh "$OUT_DIR/launch.sh"
cp /work/pkg/config.json "$OUT_DIR/config.json"
[ -f /work/pkg/icon.png ] && cp /work/pkg/icon.png "$OUT_DIR/icon.png"
chmod +x "$OUT_DIR/${APP_NAME}" "$OUT_DIR/launch.sh"

echo "=== Build finished successfully ==="
