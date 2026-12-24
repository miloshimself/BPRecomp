#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
APP_DIR="${ROOT_DIR}/Burnout Paradise - The Ultimate Box.app"
BIN_SRC="${ROOT_DIR}/build/runtime/BurnoutParadise"
ICO_SRC="${ROOT_DIR}/game/Burnout.ico"

if [[ ! -x "${BIN_SRC}" ]]; then
    echo "Error: ${BIN_SRC} not found. Run 'cmake --build build --target BurnoutParadise' first."
    exit 1
fi

echo "==> Packaging ${APP_DIR}"
rm -rf "${APP_DIR}"
mkdir -p "${APP_DIR}/Contents/MacOS" \
         "${APP_DIR}/Contents/Frameworks" \
         "${APP_DIR}/Contents/Resources"

# 1. Copy native ARM64 executable
cp "${BIN_SRC}" "${APP_DIR}/Contents/MacOS/BurnoutParadise"

# 2. Bundle libSDL3.0.dylib for standalone execution
SDL_LIB="$(otool -L "${BIN_SRC}" | awk '/libSDL3/{print $1; exit}')"
if [[ -n "${SDL_LIB}" && -f "${SDL_LIB}" ]]; then
    cp -L "${SDL_LIB}" "${APP_DIR}/Contents/Frameworks/libSDL3.0.dylib"
    chmod 755 "${APP_DIR}/Contents/Frameworks/libSDL3.0.dylib"
    install_name_tool -id "@executable_path/../Frameworks/libSDL3.0.dylib" \
        "${APP_DIR}/Contents/Frameworks/libSDL3.0.dylib"
    install_name_tool -change "${SDL_LIB}" "@executable_path/../Frameworks/libSDL3.0.dylib" \
        "${APP_DIR}/Contents/MacOS/BurnoutParadise"
    echo "  Bundled libSDL3.0.dylib"
fi

# 3. Convert Burnout.ico -> macOS BurnoutParadise.icns (multi-resolution PNG-backed ICNS)
if [[ -f "${ICO_SRC}" ]]; then
    ICONSET_TMP="/tmp/bp_iconset_$$"
    rm -rf "${ICONSET_TMP}"
    mkdir -p "${ICONSET_TMP}"
    BASE_PNG="${ICONSET_TMP}/base_256.png"
    sips -s format png "${ICO_SRC}" --out "${BASE_PNG}" >/dev/null
    for sz in 16 32 64 128 256 512 1024; do
        sips -s format png -z "${sz}" "${sz}" "${BASE_PNG}" --out "${ICONSET_TMP}/${sz}.png" >/dev/null
    done
    python3 - "${ICONSET_TMP}" "${APP_DIR}/Contents/Resources/BurnoutParadise.icns" <<'PY'
import os, struct, sys
src_dir, out_icns = sys.argv[1], sys.argv[2]
entries = [
    (b"icp4", "16.png"),
    (b"icp5", "32.png"),
    (b"icp6", "64.png"),
    (b"ic07", "128.png"),
    (b"ic08", "256.png"),
    (b"ic09", "512.png"),
    (b"ic10", "1024.png"),
]
chunks = []
for fourcc, fn in entries:
    blob = open(os.path.join(src_dir, fn), "rb").read()
    chunks.append(fourcc + struct.pack(">I", 8 + len(blob)) + blob)
body = b"".join(chunks)
with open(out_icns, "wb") as f:
    f.write(b"icns" + struct.pack(">I", 8 + len(body)) + body)
PY
    rm -rf "${ICONSET_TMP}"
    echo "  Generated BurnoutParadise.icns"
fi

# 4. Write Info.plist
cat > "${APP_DIR}/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>en</string>
    <key>CFBundleDisplayName</key>
    <string>Burnout Paradise: The Ultimate Box</string>
    <key>CFBundleExecutable</key>
    <string>BurnoutParadise</string>
    <key>CFBundleIconFile</key>
    <string>BurnoutParadise</string>
    <key>CFBundleIdentifier</key>
    <string>com.criterion.burnoutparadise.macos</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>Burnout Paradise</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>1.1.0</string>
    <key>CFBundleVersion</key>
    <string>1.1.0.0</string>
    <key>LSApplicationCategoryType</key>
    <string>public.app-category.racing-games</string>
    <key>LSMinimumSystemVersion</key>
    <string>14.0</string>
    <key>NSCameraUsageDescription</key>
    <string>Burnout Paradise uses the camera to capture your Driver's License photo and in-game Mugshots.</string>
    <key>NSHighResolutionCapable</key>
    <true/>
    <key>NSSupportsAutomaticGraphicsSwitching</key>
    <false/>
</dict>
</plist>
PLIST

# 5. Ad-hoc sign bundle for Apple Silicon execution
codesign --force --deep --sign - "${APP_DIR}"
echo "==> Successfully packaged ${APP_DIR}"
ls -lh "${APP_DIR}/Contents/MacOS/BurnoutParadise" "${APP_DIR}/Contents/Frameworks/libSDL3.0.dylib" "${APP_DIR}/Contents/Resources/BurnoutParadise.icns"
