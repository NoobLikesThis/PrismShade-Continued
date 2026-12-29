"""Check saved fixture failure diagnostics before any graphics setup."""

from pathlib import Path
import subprocess
import sys
import tempfile


def main():
   root = Path(__file__).resolve().parents[2]
   executable = Path(sys.argv[1]).resolve()
   with tempfile.TemporaryDirectory(dir=root / "out") as directory:
      result = subprocess.run([str(executable), "--unsupported-fixture-mode"], cwd=directory,
         capture_output=True, text=True, encoding="utf-8", timeout=10)
   output = result.stdout + result.stderr
   if result.returncode != 2:
      raise AssertionError(f"Expected invalid-mode exit 2, got {result.returncode}: {output}")
   failure = "FAIL stage=startup reason=Invalid fixture arguments exit-code=2"
   if failure not in output:
      raise AssertionError(f"Fixture failure was not visible in the console: {output}")
   paths = [line[len("TEST LOG "):] for line in output.splitlines() if line.startswith("TEST LOG ")]
   if len(paths) != 1:
      raise AssertionError(f"Fixture did not identify its exact saved log: {output}")
   saved = Path(paths[0]).read_text(encoding="utf-8")
   if failure not in saved or "TEST finished exit-code=2" not in saved:
      raise AssertionError(f"Saved fixture log lost the failure or result: {saved}")
   print("Fixture invalid-mode failure is visible and saved before graphics setup.")


if __name__ == "__main__":
   main()
