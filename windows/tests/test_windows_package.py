import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import tempfile
import unittest
import zipfile


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("package_windows", ROOT / "tools/package_windows.py")
assert SPEC is not None and SPEC.loader is not None
packaging = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(packaging)


class WindowsKitNames(unittest.TestCase):
   def setUp(self):
      # The fixtures live under out/ so a failed run leaves nothing outside the
      # build products directory, and a fresh checkout has no out/ yet.
      (ROOT / "out").mkdir(exist_ok=True)

   def fixture(self, root, overlay):
      build = root / "build"
      build.mkdir()
      data = bytearray(128)
      data[:2] = b"MZ"
      struct.pack_into("<I", data, 60, 64)
      data[64:68] = b"PE\0\0"
      struct.pack_into("<H", data, 68, 0x8664)
      struct.pack_into("<H", data, 88, 0x20B)
      for name in ("injector.exe", overlay, "PrismShadeRuntime.dll", "prismshade-injector.exe",
         "prismshade-depth.exe", "prismshade-depth-host.exe", "PrismShadeLoaderControl.dll",
         "PrismShadeLoaderReject.dll", "PrismShade.addon", "PrismShadeEngine.dll"):
         (build / name).write_bytes(data)
      (build / "windows-kit.json").write_text(json.dumps({"overlay_executable": overlay}))
      (root / "windows").mkdir()
      (root / "windows/TESTING.md").write_text((ROOT / "windows/TESTING.md").read_text(encoding="utf-8"), encoding="utf-8")
      (root / "windows/test-depth.ps1").write_text("exit 0\n")
      (root / "windows/observe-roblox.cmd").write_bytes((ROOT / "windows/observe-roblox.cmd").read_bytes())
      (root / "windows/test-manual.cmd").write_bytes((ROOT / "windows/test-manual.cmd").read_bytes())
      (root / "windows/test-loader.cmd").write_bytes((ROOT / "windows/test-loader.cmd").read_bytes())
      (root / "LICENSE").write_text("Test license\n")
      (root / "third_party/minhook").mkdir(parents=True)
      (root / "third_party/minhook/LICENSE.txt").write_text("Test dependency license\n")
      (root / "third_party/reshadefx").mkdir(parents=True)
      (root / "third_party/reshadefx/LICENSE.md").write_text("Test FX compiler license\n")
      (root / "third_party/imgui-docking").mkdir(parents=True)
      (root / "third_party/imgui-docking/LICENSE.txt").write_text("Test header license\n")
      (root / "THIRD-PARTY-NOTICES.md").write_text("Test notices\n")
      assets = root / "windows/assets"
      assets.mkdir(parents=True)
      (assets / "PrismShadeEngine.ini").write_text("[GENERAL]\nSkipLoadingDisabledEffects=1\n")
      (assets / "PrismShadePreset.ini").write_text("Techniques=\n")
      for relative in ("prismshade-shaders/Shaders/PrismShadeColor.fx",
         "fonts/Jua-Latin.ttf", "fonts/Jua-OFL.txt", "licenses/FX-Compiler-LICENSE.md"):
         path = assets / relative
         path.parent.mkdir(parents=True, exist_ok=True)
         path.write_text("asset\n")
      return build

   def test_renamed_build_packages_matching_executable_and_instructions(self):
      with tempfile.TemporaryDirectory(dir=ROOT / "out") as directory:
         root = Path(directory)
         build = self.fixture(root, "eurotrucks2.exe")
         archive = packaging.package_windows(root, build)
         self.assertEqual(archive.name, "PrismShade-Windows-NVIDIA-Test-x64.zip")
         with zipfile.ZipFile(archive) as package:
            names = {Path(name).name for name in package.namelist()}
            self.assertIn("eurotrucks2.exe", names)
            self.assertNotIn("overlay.exe", names)
            self.assertIn("observe-roblox.cmd", names)
            self.assertIn("test-manual.cmd", names)
            self.assertIn("test-loader.cmd", names)
            self.assertIn("PrismShadeLoaderControl.dll", names)
            self.assertIn("PrismShadeLoaderReject.dll", names)
            self.assertIn("PrismShade.addon", names)
            self.assertIn("FX-Compiler-LICENSE.md", names)
            self.assertIn("ImGui-LICENSE.txt", names)
            self.assertIn("PrismShadeEngine.ini", names)
            self.assertIn("PrismShadePreset.ini", names)
            self.assertIn("PrismShadeColor.fx", names)
            self.assertIn("Jua-Latin.ttf", names)
            prefix = "PrismShade-Windows-NVIDIA-Test-x64/"
            readme = package.read(prefix + "README.md").decode()
            self.assertIn("`eurotrucks2.exe`", readme)
            self.assertNotIn("`overlay.exe`", readme)
            self.assertIn("**Keep its live console open.**", readme)
            self.assertIn("If Roblox quits", readme)
            self.assertIn("--observe", readme)
            self.assertIn("--observe", package.read(prefix + "observe-roblox.cmd").decode())
            self.assertIn("--manual-self-test", package.read(prefix + "test-manual.cmd").decode())
            self.assertIn("%~dp0", package.read(prefix + "test-manual.cmd").decode())
            self.assertIn("test-manual.cmd", readme)
            self.assertIn("renderer opens automatically", readme)
            self.assertNotIn("ReShade", readme)
            self.assertNotIn("name automatically", readme)
            manifest = json.loads(package.read(prefix + "manifest.json"))
            self.assertEqual(manifest["overlay_executable"], "eurotrucks2.exe")
            self.assertNotIn("requires_reshade", manifest)
            self.assertEqual(manifest["engine"], "PrismShadeEngine.dll")
            self.assertIn("renderer opens automatically", manifest["startup"])
            self.assertEqual(manifest["build"], "local")
            self.assertIn("PrismShade.addon", manifest["sha256"])
            self.assertIn("PrismShade engine", manifest["menu_addon"])
            for name, digest in manifest["sha256"].items():
               self.assertEqual(hashlib.sha256(package.read(prefix + name)).hexdigest(), digest)

   def test_default_build_preserves_standard_kit(self):
      with tempfile.TemporaryDirectory(dir=ROOT / "out") as directory:
         root = Path(directory)
         archive = packaging.package_windows(root, self.fixture(root, "overlay.exe"))
         self.assertEqual(archive.name, "PrismShade-Windows-Test-x64.zip")
         with zipfile.ZipFile(archive) as package:
            self.assertIn("PrismShade-Windows-Test-x64/overlay.exe", package.namelist())
            prefix = "PrismShade-Windows-Test-x64/"
            readme = package.read(prefix + "README.md").decode()
            self.assertIn("renderer opens automatically", readme)
            self.assertNotIn("ReShade", readme)
            manifest = json.loads(package.read(prefix + "manifest.json"))
            self.assertNotIn("requires_reshade", manifest)
            self.assertIn("renderer opens automatically", manifest["startup"])

   def test_unrecognized_build_name_is_rejected(self):
      with tempfile.TemporaryDirectory(dir=ROOT / "out") as directory:
         root = Path(directory)
         build = self.fixture(root, "unexpected.exe")
         with self.assertRaises(ValueError):
            packaging.package_windows(root, build)


if __name__ == "__main__":
   unittest.main()
