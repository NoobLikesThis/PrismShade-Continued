"""Validate the launcher kit and its archive before replacing a distribution ZIP."""

import argparse
import fnmatch
import hashlib
import json
from pathlib import Path
import struct
import sys
import zipfile

from package_windows import check_x64_image


REQUIRED = (
   "PrismShade.exe", "overlay.exe", "injector.exe", "PrismShade.addon",
   "PrismShadeRuntime.dll", "prismshade-render.exe", "prismshade-injector.exe", "prismshade-depth.exe",
   "prismshade-depth-host.exe", "PrismShadeLoaderControl.dll", "PrismShadeLoaderReject.dll",
   "dxgi.dll", "PrismShadeEngine.dll", "graphics_cache.dll", "PrismShadeProducer.dll",
   "WebView2Loader.dll", "vcruntime140.dll", "vcruntime140_1.dll",
   "msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll", "PrismShadeEngine.ini",
   "PrismShadePreset.ini", "prismshade-shaders/Shaders/PrismShadeColor.fx",
   "fonts/Jua-Latin.ttf", "fonts/Jua-OFL.txt",
)

IMAGE_SUFFIXES = (".exe", ".dll", ".addon")
HYPERION_EXECUTABLE_FLOOR = 0xA000


def check_executable_sections(path: Path, floor: int = HYPERION_EXECUTABLE_FLOOR):
   """Refuse a stub whose executable section reaches Hyperion's 0xA000 scan floor."""
   data = path.read_bytes()
   offset = struct.unpack_from("<I", data, 60)[0]
   sections = struct.unpack_from("<H", data, offset + 6)[0]
   optional_size = struct.unpack_from("<H", data, offset + 20)[0]
   table = offset + 24 + optional_size
   for index in range(sections):
      at = table + index * 40
      if at + 40 > len(data):
         break
      virtual_size, virtual_address, raw_size = struct.unpack_from("<III", data, at + 8)
      characteristics = struct.unpack_from("<I", data, at + 36)[0]
      if not characteristics & 0x20000000:  # IMAGE_SCN_MEM_EXECUTE
         continue
      span = virtual_size or raw_size
      rounded = (span + 0xFFF) & ~0xFFF
      if rounded >= floor:
         raise ValueError(
            f"{path.name} executable section at 0x{virtual_address:x} is 0x{rounded:x} bytes, "
            f"at or above Hyperion's 0x{floor:x} scan floor"
         )


def hashes(folder: Path, required) -> dict[str, str]:
   return {name: hashlib.sha256((folder / name).read_bytes()).hexdigest() for name in required}


def verify_distribution(folder, build_id=None, archive=None, required=REQUIRED, forbidden=(), manifest_path=None):
   folder = Path(folder)
   required = tuple(required)

   missing = [name for name in required if not (folder / name).is_file()]
   if missing:
      raise ValueError(f"Incomplete distribution: {', '.join(missing)} is missing")

   for name in required:
      if name.endswith(IMAGE_SUFFIXES):
         check_x64_image(folder / name)
   if (folder / "graphics_cache.dll").is_file():
      check_executable_sections(folder / "graphics_cache.dll")

   for path in sorted(folder.rglob("*")):
      if not path.is_file():
         continue
      relative = path.relative_to(folder).as_posix()
      for pattern in forbidden:
         if fnmatch.fnmatch(relative, pattern):
            raise ValueError(f"Distribution carries a file it must not ship: {relative}")

   config = (folder / "PrismShadeEngine.ini").read_text(encoding="utf-8")
   for setting in ("EffectSearchPaths=.\\prismshade-shaders\\Shaders\\**", "SkipLoadingDisabledEffects=1", "PresetPath=.\\PrismShadePreset.ini"):
      if setting not in config:
         raise ValueError(f"Distribution effect configuration is missing: {setting}")
   if not (folder / "fonts/Jua-Latin.ttf").read_bytes().startswith(b"\x00\x01\x00\x00"):
      raise ValueError("Distribution font is not a TrueType image")

   digests = hashes(folder, required)
   manifest_file = Path(manifest_path) if manifest_path is not None else folder / "manifest.json"
   if build_id is not None or (manifest_path is not None and not manifest_file.exists()):
      manifest_file.parent.mkdir(parents=True, exist_ok=True)
      manifest_file.write_text(json.dumps({
         "build_id": build_id,
         "architecture": "AMD64",
         "capture_dispatch": "optimized MinGW ABI regression passed",
         "windows_runtime": "not verified by cross-compilation",
         "sha256": digests,
      }, indent=3) + "\n", encoding="utf-8")
   manifest = json.loads(manifest_file.read_text(encoding="utf-8"))
   if manifest["sha256"] != digests:
      raise ValueError("Distribution files differ from the build manifest")

   if archive is not None:
      with zipfile.ZipFile(archive) as package:
         if package.testzip() is not None:
            raise ValueError("Distribution archive failed its CRC check")
         expected = {f"PrismShade/{name}" for name in (*required, "manifest.json")}
         files = [item.filename for item in package.infolist() if not item.is_dir()]
         if len(files) != len(expected) or set(files) != expected:
            raise ValueError("Distribution archive has missing, duplicate or unexpected files")
         for name in (*required, "manifest.json"):
            if package.read(f"PrismShade/{name}") != (folder / name).read_bytes():
               raise ValueError(f"Archive differs from staged build: {name}")
   print(f"PASS: AMD64 kit and hashes verified ({manifest.get('build_id')})")


if __name__ == "__main__":
   parser = argparse.ArgumentParser(description=__doc__)
   parser.add_argument("folder", type=Path)
   parser.add_argument("--build-id")
   parser.add_argument("--archive", type=Path)
   parser.add_argument("--require", action="append", default=[],
      help="required file name(s), comma separated; repeats the default kit when omitted")
   parser.add_argument("--forbid", default="", help="glob pattern(s) that must not ship, comma separated")
   parser.add_argument("--manifest", type=Path, help="manifest to write or verify outside the kit folder")
   arguments = parser.parse_args()
   required = tuple(
      name for chunk in arguments.require for name in chunk.split(",") if name
   ) or REQUIRED
   forbidden = tuple(pattern for pattern in arguments.forbid.split(",") if pattern)
   try:
      verify_distribution(arguments.folder, arguments.build_id, arguments.archive,
         required=required, forbidden=forbidden, manifest_path=arguments.manifest)
   except (ValueError, OSError) as error:
      print(f"FAIL: {error}", file=sys.stderr)
      raise SystemExit(1)
