#!/usr/bin/env bash
# Stages a self-contained copy of VidBox for Linux or macOS and archives it. Called by "./build.sh --release".
#   scripts/package.sh <BuildDir> <OutDir> <rid>
#
# Linux (linux-x64, linux-arm64) -> <OutDir>/VidBox-<version>-<rid>.tar.gz
#   VidBox/VidBox                  the app (self-contained .NET)
#   VidBox/libVidBoxCore.so        the engine library, with FFmpeg's libavcodec/libavutil next to it
#   VidBox/*.so, *.dll             .NET runtime and UI libraries (Avalonia, SkiaSharp, ...)
#   VidBox/vidbox.desktop          desktop entry (copy to ~/.local/share/applications and fix Exec= to install)
#   VidBox/licenses/               third-party licenses
#
# macOS (osx-arm64, osx-x64) -> <OutDir>/VidBox-<version>-<rid>.zip
#   VidBox.app/Contents/MacOS/     the app, libVidBoxCore.dylib, FFmpeg's dylibs and the .NET/UI libraries
#   VidBox.app/Contents/Info.plist
#   VidBox.app/Contents/Resources/licenses/
#   The bundle is ad-hoc signed only. Distributing it outside your own machines needs a Developer ID signature
#   and notarization (codesign --options runtime, xcrun notarytool), or Gatekeeper will block it.
set -euo pipefail
BUILD_DIR="${1:?build dir}"
OUT_DIR="${2:?output dir}"
RID="${3:?runtime id}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
APP="$BUILD_DIR/app"

[ -x "$APP/VidBox" ] || { echo "ERROR: $APP/VidBox not found (build.sh publishes it)" >&2; exit 1; }

VERSION="$(sed -n 's/.*"version-string"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$ROOT/vcpkg.json" | head -n1)"
[ -n "$VERSION" ] || { echo "ERROR: no version-string in vcpkg.json" >&2; exit 1; }
NAME="VidBox-$VERSION-$RID"
mkdir -p "$OUT_DIR"

# --- third-party licenses into $1 ---
collect_licenses() {
  local lic="$1"
  mkdir -p "$lic"
  for f in "$ROOT"/third_party/json/LICENSE* "$ROOT"/third_party/json/COPYING*; do
    [ -f "$f" ] && cp "$f" "$lic/json-$(basename "$f")"
  done
  # FFmpeg (LGPL, shipped as replaceable shared libraries), miniaudio, and the static vcpkg packages
  # (libdatachannel, OpenSSL, libsrtp, usrsctp, libjuice, plog).
  for f in "$ROOT"/third_party/ffmpeg-*/LICENSE.txt; do [ -f "$f" ] && cp "$f" "$lic/FFmpeg-LICENSE.txt"; done
  for f in "$BUILD_DIR"/_deps/miniaudio-src/LICENSE*; do [ -f "$f" ] && cp "$f" "$lic/miniaudio-LICENSE.txt"; done
  for d in "$ROOT"/vcpkg_installed/*/share/*/; do
    [ -f "$d/copyright" ] && cp "$d/copyright" "$lic/$(basename "$d")-copyright.txt"
  done
  # .NET packages in the app (Avalonia, SkiaSharp, HarfBuzzSharp, CommunityToolkit.Mvvm, the .NET runtime, ...):
  # the license files inside each restored package, found through the project's restore output.
  local assets="$ROOT/ui/VidBox.UI/obj/project.assets.json"
  if [ ! -f "$assets" ]; then
    echo "ERROR: $assets not found (build.sh restores the UI project first)" >&2; exit 1
  fi
  if ! command -v python3 >/dev/null; then
    echo "WARNING: python3 not found; NuGet package licenses were not collected" >&2; return
  fi
  python3 - "$assets" "$lic" <<'PY'
import glob, json, os, re, shutil, sys
assets, out = sys.argv[1], sys.argv[2]
data = json.load(open(assets, encoding="utf-8"))
root = next(iter(data["packageFolders"]))
pat = re.compile(r"^(LICENSE|LICENCE|COPYING|THIRD-PARTY-NOTICES)", re.I)
for name, lib in data["libraries"].items():
    if lib.get("type") != "package":
        continue
    d = os.path.join(root, lib["path"])
    if not os.path.isdir(d):
        continue
    files = sorted(f for f in os.listdir(d) if os.path.isfile(os.path.join(d, f)) and pat.match(f))
    if files:
        shutil.copy(os.path.join(d, files[0]), os.path.join(out, "nuget-" + name.replace("/", "-") + "-" + files[0]))
PY
}

case "$RID" in
  linux-*)
    STAGE="$OUT_DIR/VidBox"
    ARCHIVE="$OUT_DIR/$NAME.tar.gz"
    rm -rf "$STAGE" "$ARCHIVE"
    mkdir -p "$STAGE"
    cp -R "$APP"/. "$STAGE"/
    [ -f "$STAGE/libVidBoxCore.so" ] || { echo "ERROR: libVidBoxCore.so missing from the app" >&2; exit 1; }
    cp "$ROOT/packaging/linux/vidbox.desktop" "$STAGE/"
    collect_licenses "$STAGE/licenses"
    tar -C "$OUT_DIR" -czf "$ARCHIVE" VidBox
    ;;
  osx-*)
    BUNDLE="$OUT_DIR/VidBox.app"
    ARCHIVE="$OUT_DIR/$NAME.zip"
    rm -rf "$BUNDLE" "$ARCHIVE"
    mkdir -p "$BUNDLE/Contents/MacOS" "$BUNDLE/Contents/Resources"
    cp -R "$APP"/. "$BUNDLE/Contents/MacOS/"
    [ -f "$BUNDLE/Contents/MacOS/libVidBoxCore.dylib" ] || { echo "ERROR: libVidBoxCore.dylib missing from the app" >&2; exit 1; }
    sed "s/@VERSION@/$VERSION/g" "$ROOT/packaging/macos/Info.plist" > "$BUNDLE/Contents/Info.plist"
    collect_licenses "$BUNDLE/Contents/Resources/licenses"
    # Ad-hoc signature: required for arm64 binaries to run at all; not enough for distribution (see above).
    codesign --force --deep --sign - "$BUNDLE"
    ditto -c -k --sequesterRsrc --keepParent "$BUNDLE" "$ARCHIVE"
    ;;
  *)
    echo "ERROR: unsupported runtime id '$RID'" >&2; exit 1 ;;
esac

echo "Package: $ARCHIVE ($(du -h "$ARCHIVE" | cut -f1))"
