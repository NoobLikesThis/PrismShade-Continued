#!/usr/bin/env bash
# Build a distributable zip for testers from macOS.
# Produces: out/PrismShade-Windows-x64.zip
#
# Requirements:
#   brew install mingw-w64 p7zip
#   rustup target add x86_64-pc-windows-gnu
#   node / npm

set -euo pipefail

export PATH="$HOME/.cargo/bin:$PATH"

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LAUNCHER="$ROOT/launcher"
ARTIFACTS="$ROOT/out/mingw-check/artifacts"
OUT="$ROOT/out"
ZIP_DIR="$OUT/zip-staging/PrismShade"
TARGET="x86_64-pc-windows-gnu"
BUILD_ID="$(date -u +%Y%m%dT%H%M%SZ)-hybrid-ui"

echo "==> checking prerequisites"

if ! command -v x86_64-w64-mingw32-gcc &>/dev/null; then
   echo "error: mingw-w64 not found — run: brew install mingw-w64" >&2
   exit 1
fi

SEVENZIP=""
if command -v 7zz &>/dev/null; then
   SEVENZIP="7zz"
elif command -v 7z &>/dev/null; then
   SEVENZIP="7z"
else
   echo "error: 7z not found — run: brew install p7zip" >&2
   exit 1
fi

if ! rustup target list --installed | grep -q "$TARGET"; then
   echo "==> adding rust target $TARGET"
   rustup target add "$TARGET"
fi

KIT_FILES=(
   "injector.exe"
   "overlay.exe"
   "PrismShadeRuntime.dll"
   "prismshade-injector.exe"
   "prismshade-depth.exe"
   "prismshade-depth-host.exe"
   "PrismShadeLoaderControl.dll"
   "PrismShadeLoaderReject.dll"
   "PrismShade.addon"
)

echo "==> building current Windows kit ($BUILD_ID)"
cmake -S "$ROOT/windows" -B "$OUT/host-tests" -DBUILD_TESTING=ON
cmake --build "$OUT/host-tests" --parallel 4
ctest --test-dir "$OUT/host-tests" --output-on-failure
cmake -S "$ROOT/windows" -B "$OUT/mingw-check" \
   -DCMAKE_TOOLCHAIN_FILE="$ROOT/windows/cmake/mingw-x64.cmake" \
   -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
   -DPRISMSHADE_WINDOWS_OVERLAY_NAME=overlay.exe -DPRISMSHADE_BUILD_ID="$BUILD_ID"
cmake --build "$OUT/mingw-check" --parallel 4 --target \
   injector overlay PrismShadeRuntime prismshade-injector prismshade-depth \
   prismshade-depth-host PrismShadeLoaderControl PrismShadeLoaderReject PrismShadeAddon
ctest --test-dir "$OUT/mingw-check" -R '^prismshade_(windows_capture_dispatch|imgui_return_coverage)$' --output-on-failure

echo "==> staging kit files"
LAUNCHER_KIT="$OUT/launcher-kit"
rm -rf "$LAUNCHER_KIT"
mkdir -p "$LAUNCHER_KIT"
for f in "${KIT_FILES[@]}"; do
   cp "$ARTIFACTS/$f" "$LAUNCHER_KIT/$f"
done

echo "==> building frontend"
npm --prefix "$LAUNCHER" ci --silent
npm --prefix "$LAUNCHER" run typecheck
npm --prefix "$LAUNCHER" test
npm --prefix "$LAUNCHER" run build

echo "==> cross-compiling launcher for Windows"
cd "$LAUNCHER/src-tauri"

# MinGW dlltool chokes on paths with spaces — build under /tmp
export CARGO_TARGET_DIR="/tmp/psbuild-launcher"
export CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER="x86_64-w64-mingw32-gcc"
# Strip devUrl so the binary embeds the frontend instead of loading from localhost
export TAURI_CONFIG='{"build":{"devUrl":null}}'

cargo build --locked --release --target "$TARGET"
unset TAURI_CONFIG

echo "==> fetching ReShade (addon build, 64-bit)"
RESHADE_VERSION="6.8.0"
RESHADE_CACHE="/tmp/reshade-${RESHADE_VERSION}"
RESHADE_DLL="$RESHADE_CACHE/ReShade64.dll"
if [ ! -f "$RESHADE_DLL" ]; then
   mkdir -p "$RESHADE_CACHE"
   curl -fsSL \
      "https://reshade.me/downloads/ReShade_Setup_${RESHADE_VERSION}_Addon.exe" \
      -o "$RESHADE_CACHE/setup.exe"
   "$SEVENZIP" e "$RESHADE_CACHE/setup.exe" -o"$RESHADE_CACHE" -y "ReShade64.dll" >/dev/null
   if [ ! -f "$RESHADE_DLL" ]; then
      echo "error: ReShade64.dll not found in installer — the filename may have changed" >&2
      echo "       extracted files:" >&2
      ls "$RESHADE_CACHE" >&2
      exit 1
   fi
fi

echo "==> fetching MSVC runtime DLLs"
VCREDIST_CACHE="/tmp/vcredist-2022"
VCREDIST_DLL_DIR="$VCREDIST_CACHE/dlls"
if [ ! -f "$VCREDIST_DLL_DIR/vcruntime140.dll" ]; then
   mkdir -p "$VCREDIST_CACHE"
   curl -fsSL "https://aka.ms/vs/17/release/vc_redist.x64.exe" -o "$VCREDIST_CACHE/vc_redist.exe"

   # WiX Burn bundle layout: exe → outer CABs (u* files) + embedded CABs at MSCF offsets.
   # The second embedded CAB contains intermediate files (a0-a13); one of those is itself
   # a CAB holding the amd64 DLLs with _amd64 suffixes. Use Python to find and unpack them.
   python3 - "$VCREDIST_CACHE/vc_redist.exe" "$VCREDIST_DLL_DIR" <<'PYEOF'
import sys, os, subprocess, tempfile

exe_path = sys.argv[1]
out_dir   = sys.argv[2]
os.makedirs(out_dir, exist_ok=True)

with open(exe_path, "rb") as f:
    data = f.read()

# Find all embedded CABs by their MSCF signature.
sig = b"MSCF"
offsets = []
start = 0
while True:
    pos = data.find(sig, start)
    if pos == -1:
        break
    offsets.append(pos)
    start = pos + 1

tmp = tempfile.mkdtemp(prefix="vcredist-")

def extract(src, dst):
    os.makedirs(dst, exist_ok=True)
    subprocess.run(["7z", "e", src, f"-o{dst}", "-y"], capture_output=True)

for i, off in enumerate(offsets):
    cab = os.path.join(tmp, f"cab_{i}.cab")
    with open(cab, "wb") as f:
        f.write(data[off:])

    mid = os.path.join(tmp, f"mid_{i}")
    extract(cab, mid)

    # Recurse one level: each extracted file might itself be a CAB.
    for entry in os.listdir(mid):
        entry_path = os.path.join(mid, entry)
        inner = os.path.join(tmp, f"inner_{i}_{entry}")
        extract(entry_path, inner)
        if os.path.isdir(inner):
            for name in os.listdir(inner):
                if name.endswith("_amd64"):
                    plain = name[:-len("_amd64")]
                    src_f = os.path.join(inner, name)
                    dst_f = os.path.join(out_dir, plain)
                    if not os.path.exists(dst_f):
                        os.rename(src_f, dst_f)

print("done")
PYEOF

   if [ ! -f "$VCREDIST_DLL_DIR/vcruntime140.dll" ]; then
      echo "error: could not extract MSVC runtime DLLs from vc_redist.exe" >&2
      echo "       extracted files in $VCREDIST_DLL_DIR:" >&2
      ls "$VCREDIST_DLL_DIR" >&2
      exit 1
   fi
fi

VCRT_DLLS=(
   "vcruntime140.dll"
   "vcruntime140_1.dll"
   "msvcp140.dll"
   "msvcp140_1.dll"
   "msvcp140_2.dll"
)

echo "==> fetching WebView2Loader.dll"
WEBVIEW2_VERSION="1.0.2739.15"
WEBVIEW2_CACHE="/tmp/webview2-${WEBVIEW2_VERSION}"
WEBVIEW2_DLL="$WEBVIEW2_CACHE/build/native/x64/WebView2Loader.dll"
if [ ! -f "$WEBVIEW2_DLL" ]; then
   mkdir -p "$WEBVIEW2_CACHE"
   curl -fsSL "https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/${WEBVIEW2_VERSION}" \
      -o "$WEBVIEW2_CACHE/pkg.zip"
   unzip -q "$WEBVIEW2_CACHE/pkg.zip" "build/native/x64/WebView2Loader.dll" -d "$WEBVIEW2_CACHE"
fi

echo "==> staging zip"
rm -rf "$OUT/zip-staging"
mkdir -p "$ZIP_DIR"

cp "/tmp/psbuild-launcher/$TARGET/release/prismshade-windows-launcher.exe" "$ZIP_DIR/PrismShade.exe"
cp "$WEBVIEW2_DLL" "$ZIP_DIR/WebView2Loader.dll"
cp "$RESHADE_DLL" "$ZIP_DIR/dxgi.dll"

# Include offline effects, their actual search paths, the default preset and
# the same licensed Jua face used by the other PrismShade interfaces.
cp -R "$ROOT/windows/assets/." "$ZIP_DIR/"

for dll in "${VCRT_DLLS[@]}"; do
   cp "$VCREDIST_DLL_DIR/$dll" "$ZIP_DIR/$dll"
done

for f in "${KIT_FILES[@]}"; do
   cp "$LAUNCHER_KIT/$f" "$ZIP_DIR/$f"
done

python3 "$ROOT/tools/verify_distribution.py" "$ZIP_DIR" --build-id "$BUILD_ID"

echo "==> creating zip"
cd "$OUT/zip-staging"
rm -f "$OUT/PrismShade-Windows-x64.pending.zip"
zip -qr "$OUT/PrismShade-Windows-x64.pending.zip" "PrismShade"
python3 "$ROOT/tools/verify_distribution.py" "$ZIP_DIR" --archive "$OUT/PrismShade-Windows-x64.pending.zip"
mv "$OUT/PrismShade-Windows-x64.pending.zip" "$OUT/PrismShade-Windows-x64.zip"
shasum -a 256 "$OUT/PrismShade-Windows-x64.zip" > "$OUT/PrismShade-Windows-x64.zip.sha256"

echo ""
echo "Done: $OUT/PrismShade-Windows-x64.zip"
echo ""
echo "Testers: extract the zip, run PrismShade.exe, open Roblox. ReShade is bundled — no separate install needed."
