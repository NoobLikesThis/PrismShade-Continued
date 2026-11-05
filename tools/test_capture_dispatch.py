"""Check optimized MinGW WinRT dispatch without requiring a Windows runner.

Windows implements the capture interfaces outside this translation unit. GCC must
emit vtable dispatch, not devirtualize them to __cxa_pure_virtual. This catches the
startup crash in the release binary, which ordinary compilation/linking misses.
"""

import argparse
from pathlib import Path
import subprocess
import tempfile


def check_capture_dispatch(compiler, nm, source):
   with tempfile.TemporaryDirectory(prefix="prismshade-capture-abi-") as temporary:
      output = Path(temporary) / "capture.obj"
      subprocess.run([
         compiler, "-std=c++17", "-O3", "-DNDEBUG", "-DUNICODE", "-D_UNICODE",
         "-Wall", "-Wextra", "-Wpedantic", "-Wconversion", "-Wshadow", "-Werror",
         "-c", str(source), "-o", str(output),
      ], check=True)
      symbols = subprocess.run([nm, "-u", str(output)], check=True, capture_output=True, text=True).stdout
      if "__cxa_pure_virtual" in symbols:
         raise RuntimeError(
            "Capture ABI regression: optimized WinRT calls target __cxa_pure_virtual. "
            "Interfaces implemented by Windows must have external linkage."
         )
   print("PASS: optimized capture code has no pure-virtual dispatch targets")


if __name__ == "__main__":
   parser = argparse.ArgumentParser(description=__doc__)
   parser.add_argument("--compiler", default="x86_64-w64-mingw32-g++")
   parser.add_argument("--nm", default="x86_64-w64-mingw32-nm")
   parser.add_argument("--source", type=Path, default=Path(__file__).resolve().parent.parent / "windows/overlay/MSWindowCapture.cpp")
   arguments = parser.parse_args()
   check_capture_dispatch(arguments.compiler, arguments.nm, arguments.source)
