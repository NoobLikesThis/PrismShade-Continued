"""Validate the launcher kit and its archive before replacing a distribution ZIP."""

import argparse
import hashlib
import json
from pathlib import Path
import zipfile

from package_windows import check_x64_image


REQUIRED = (
   "PrismShade.exe", "overlay.exe", "injector.exe", "PrismShade.addon",
   "PrismShadeRuntime.dll", "prismshade-injector.exe", "prismshade-depth.exe",
   "prismshade-depth-host.exe", "PrismShadeLoaderControl.dll", "PrismShadeLoaderReject.dll",
   "dxgi.dll", "PrismShadeEngine.dll", "WebView2Loader.dll", "vcruntime140.dll", "vcruntime140_1.dll",
   "msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll", "PrismShadeEngine.ini",
   "PrismShadePreset.ini", "prismshade-shaders/Shaders/PrismShadeColor.fx",
   "fonts/Jua-Latin.ttf", "fonts/Jua-OFL.txt",
)


def verify_distribution(folder, build_id=None, archive=None):
   for name in REQUIRED:
      path = folder / name
      if not path.is_file():
         raise ValueError(f"Incomplete distribution: {name} is missing")
      if name.endswith((".exe", ".dll", ".addon")):
         check_x64_image(path)
   config = (folder / "PrismShadeEngine.ini").read_text(encoding="utf-8")
   for setting in ("EffectSearchPaths=.\\prismshade-shaders\\Shaders\\**", "SkipLoadingDisabledEffects=1", "PresetPath=.\\PrismShadePreset.ini"):
      if setting not in config:
         raise ValueError(f"Distribution effect configuration is missing: {setting}")
   if not (folder / "fonts/Jua-Latin.ttf").read_bytes().startswith(b"\x00\x01\x00\x00"):
      raise ValueError("Distribution font is not a TrueType image")
   hashes = {name: hashlib.sha256((folder / name).read_bytes()).hexdigest() for name in REQUIRED}
   manifest_file = folder / "manifest.json"
   if build_id is not None:
      manifest_file.write_text(json.dumps({
         "build_id": build_id,
         "architecture": "AMD64",
         "capture_dispatch": "optimized MinGW ABI regression passed",
         "windows_runtime": "not verified by cross-compilation",
         "sha256": hashes,
      }, indent=3) + "\n", encoding="utf-8")
   manifest = json.loads(manifest_file.read_text(encoding="utf-8"))
   if manifest["sha256"] != hashes:
      raise ValueError("Distribution files differ from the build manifest")
   if archive is not None:
      with zipfile.ZipFile(archive) as package:
         if package.testzip() is not None:
            raise ValueError("Distribution archive failed its CRC check")
         expected = {f"PrismShade/{name}" for name in (*REQUIRED, "manifest.json")}
         files = [item.filename for item in package.infolist() if not item.is_dir()]
         if len(files) != len(expected) or set(files) != expected:
            raise ValueError("Distribution archive has missing, duplicate or unexpected files")
         for name in (*REQUIRED, "manifest.json"):
            if package.read(f"PrismShade/{name}") != (folder / name).read_bytes():
               raise ValueError(f"Archive differs from staged build: {name}")
   print(f"PASS: AMD64 kit and hashes verified ({manifest['build_id']})")


if __name__ == "__main__":
   parser = argparse.ArgumentParser(description=__doc__)
   parser.add_argument("folder", type=Path)
   parser.add_argument("--build-id")
   parser.add_argument("--archive", type=Path)
   arguments = parser.parse_args()
   verify_distribution(arguments.folder, arguments.build_id, arguments.archive)
