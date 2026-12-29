import importlib.util
import tempfile
import unittest
import subprocess
from pathlib import Path
from unittest.mock import patch


SCRIPT = Path(__file__).resolve().parents[2] / "tools/verify_repository.py"
SPEC = importlib.util.spec_from_file_location("verify_repository", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
repository = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(repository)


class WindowsSourceCoverage(unittest.TestCase):
   def test_windows_implementation_requires_its_cmake_entry(self):
      with tempfile.TemporaryDirectory() as directory:
         root = Path(directory)
         (root / "CMakeLists.txt").write_text("engine/Runtime.cpp\n", encoding="utf-8")
         (root / "windows").mkdir()
         windows_cmake = root / "windows/CMakeLists.txt"
         windows_cmake.write_text("transport/Frame.cpp\n", encoding="utf-8")
         files = ["engine/Runtime.cpp", "windows/transport/Frame.cpp", "windows/overlay/Host.cpp"]
         self.assertEqual(repository.verify_cmake_sources(root, files),
            ["CMake target omits implementation unit: windows/overlay/Host.cpp"])

         windows_cmake.write_text("transport/Frame.cpp\noverlay/Host.cpp\n", encoding="utf-8")
         self.assertEqual(repository.verify_cmake_sources(root, files), [])

   def test_windows_manifest_cannot_cover_a_missing_mac_entry(self):
      with tempfile.TemporaryDirectory() as directory:
         root = Path(directory)
         (root / "CMakeLists.txt").write_text("", encoding="utf-8")
         (root / "windows").mkdir()
         (root / "windows/CMakeLists.txt").write_text("engine/Runtime.cpp\n", encoding="utf-8")
         self.assertEqual(repository.verify_cmake_sources(root, ["engine/Runtime.cpp"]),
            ["CMake target omits implementation unit: engine/Runtime.cpp"])

   def test_windows_checks_git_executable_mode(self):
      with tempfile.TemporaryDirectory() as directory:
         root = Path(directory)
         (root / "tools").mkdir()
         (root / "tools/run.sh").write_text("#!/bin/bash\n", encoding="utf-8")
         subprocess.run(["git", "init", "--quiet"], cwd=root, check=True)
         subprocess.run(["git", "add", "--chmod=+x", "tools/run.sh"], cwd=root, check=True)
         with patch.object(repository.os, "name", "nt"):
            self.assertEqual(repository.verify_script_modes(root, ["tools/run.sh"]), [])

         subprocess.run(["git", "update-index", "--chmod=-x", "tools/run.sh"], cwd=root, check=True)
         with patch.object(repository.os, "name", "nt"):
            self.assertEqual(repository.verify_script_modes(root, ["tools/run.sh"]),
               ["tools/run.sh: script is not executable"])


if __name__ == "__main__":
   unittest.main()
