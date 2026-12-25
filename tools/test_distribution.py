"""Regression controls for incomplete, stale and corrupted launcher kits."""

from pathlib import Path
import struct
import tempfile
import unittest
import zipfile

from verify_distribution import REQUIRED, verify_distribution


class DistributionTests(unittest.TestCase):
   def setUp(self):
      self.temporary = tempfile.TemporaryDirectory()
      self.addCleanup(self.temporary.cleanup)
      self.folder = Path(self.temporary.name) / "kit"
      self.folder.mkdir()
      image = bytearray(128)
      image[:2] = b"MZ"
      struct.pack_into("<I", image, 60, 64)
      image[64:68] = b"PE\0\0"
      struct.pack_into("<H", image, 68, 0x8664)
      struct.pack_into("<H", image, 88, 0x20B)
      for name in REQUIRED:
         destination = self.folder / name
         destination.parent.mkdir(parents=True, exist_ok=True)
         asset = Path(__file__).resolve().parent.parent / "windows/assets" / name
         destination.write_bytes(asset.read_bytes() if asset.is_file() else image)

   def archive(self, extra=None):
      archive = self.folder.parent / "kit.zip"
      with zipfile.ZipFile(archive, "w") as package:
         for name in (*REQUIRED, "manifest.json"):
            package.write(self.folder / name, f"PrismShade/{name}")
         if extra:
            package.writestr("PrismShade/stale.dll", b"stale")
      return archive

   def test_complete_kit_and_archive(self):
      verify_distribution(self.folder, "test")
      verify_distribution(self.folder, archive=self.archive())

   def test_missing_offline_effect_is_rejected(self):
      (self.folder / "prismshade-shaders/Shaders/PrismShadeColor.fx").unlink()
      with self.assertRaisesRegex(ValueError, "PrismShadeColor.fx is missing"):
         verify_distribution(self.folder, "test")

   def test_missing_search_paths_are_rejected(self):
      (self.folder / "PrismShadeEngine.ini").write_text("[INSTALL]\nBasePath=.\n")
      with self.assertRaisesRegex(ValueError, "effect configuration is missing"):
         verify_distribution(self.folder, "test")

   def test_missing_addon_is_rejected(self):
      (self.folder / "PrismShade.addon").unlink()
      with self.assertRaisesRegex(ValueError, "PrismShade.addon is missing"):
         verify_distribution(self.folder, "test")

   def test_changed_overlay_cannot_reuse_a_manifest(self):
      verify_distribution(self.folder, "test")
      with (self.folder / "overlay.exe").open("ab") as image:
         image.write(b"changed")
      with self.assertRaisesRegex(ValueError, "differ from the build manifest"):
         verify_distribution(self.folder)

   def test_stale_archive_entry_is_rejected(self):
      verify_distribution(self.folder, "test")
      with self.assertRaisesRegex(ValueError, "unexpected files"):
         verify_distribution(self.folder, archive=self.archive(extra=True))

   def test_archive_must_contain_the_current_overlay(self):
      verify_distribution(self.folder, "test")
      archive = self.archive()
      with (self.folder / "overlay.exe").open("ab") as image:
         image.write(b"new build")
      verify_distribution(self.folder, "new-build")
      with self.assertRaisesRegex(ValueError, "Archive differs"):
         verify_distribution(self.folder, archive=archive)

   def graphics_cache_with_section(self, size):
      image = bytearray(0x200)
      image[:2] = b"MZ"
      struct.pack_into("<I", image, 60, 0x40)
      image[0x40:0x44] = b"PE\0\0"
      struct.pack_into("<H", image, 0x44, 0x8664)
      struct.pack_into("<H", image, 0x46, 1)
      struct.pack_into("<H", image, 0x54, 0xF0)
      struct.pack_into("<H", image, 0x58, 0x20B)
      section = 0x40 + 24 + 0xF0
      struct.pack_into("<I", image, section + 8, size)
      struct.pack_into("<I", image, section + 12, 0x1000)
      struct.pack_into("<I", image, section + 36, 0x60000020)
      return image

   def test_over_floor_graphics_cache_is_rejected(self):
      (self.folder / "graphics_cache.dll").write_bytes(self.graphics_cache_with_section(0xA000))
      with self.assertRaisesRegex(ValueError, "scan floor"):
         verify_distribution(self.folder, "test")

   def test_under_floor_graphics_cache_is_accepted(self):
      (self.folder / "graphics_cache.dll").write_bytes(self.graphics_cache_with_section(0x9000))
      verify_distribution(self.folder, "test")


if __name__ == "__main__":
   unittest.main()
