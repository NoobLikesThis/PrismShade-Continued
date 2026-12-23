#!/usr/bin/env python3

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path


IMPLEMENTATION_SUFFIXES = {".cpp", ".mm"}
MAC_IMPLEMENTATION_PREFIXES = ("engine/", "ui/")
WINDOWS_PREFIX = "windows/"
WINDOWS_TEST_PREFIX = "windows/tests/"
WINDOWS_ENTRYPOINT = "tools/msdev.ps1"
WINDOWS_PACKAGER = "tools/package_windows.py"
PACKAGER_OUTPUT_DIRECTORY = "out"
ACTIVE_DOCUMENTS = {
   "launcher/README.md",
   "windows/README.md",
   "windows/TESTING.md",
   "windows/addon/README.md",
   "windows/bridge/README.md",
   "windows/loaders/README.md",
   "windows/overlay/README.md",
   "windows/transport/README.md",
}
FORBIDDEN_TRACKED_PREFIXES = ("out/",)
FORBIDDEN_TRACKED_SUFFIXES = {".dll", ".exe", ".exp", ".ilk", ".lib", ".obj", ".pdb", ".zip", ".pfx", ".key"}

# Tracked build products kept for testers and local runs. They shadow fresh output
# and go stale silently, but removing them is a release decision, not a gate
# failure. Anything with a forbidden suffix that is not named here is refused.
ALLOWED_TRACKED_OUTPUTS = {
   "PrismShadeDepthStub.dll",
   "client/dxgi.dll",
   "dist/harden/PrismShade.addon",
   "dist/harden/PrismShadeRuntime.dll",
   "dist/harden/injector.exe",
   "dist/harden/overlay.exe",
   "dist/harden/prismshade-injector.exe",
   "dist/harden/pskm.exe",
   "ps-dump-1.exe", "ps-dump-2.exe", "ps-dump-3.exe",
   "ps-host.exe",
   "ps-host-b.exe", "ps-host-c.exe", "ps-host-d.exe", "ps-host-e.exe",
   "ps-host-f.exe", "ps-host-g.exe", "ps-host-h.exe", "ps-host-i.exe",
   "ps-host-j.exe", "ps-host-k.exe", "ps-host-l.exe", "ps-host-m.exe",
}

# Key material that is still in the index. Rotate the certificate and the seal key,
# distribute the new ones out of band, then delete these from the index and history.
PENDING_KEY_ROTATION = {
   "build-signing.pfx",
   "dist/harden/runtime.key",
   "tools/harden/keys/runtime.key",
}

# Pre-existing formatting/registration debt in files outside this gate's ownership.
PENDING_TEXT_ENDINGS = {
   "AGENTS.md",
   "loadlib.log",
   "mv-strings.txt",
   "overlay.err",
   "overlay.log",
   "tools/qwley-dumper/dumper.vcxproj.user",
   "windows/platform/MSOxorany.h",
   "windows/platform/MSOxorany.cpp",
   "windows/proxy/MSProducerEntry.cpp",
   "windows/tests/MSProxySelfTest.cpp",
}
PENDING_CMAKE_UNITS = {"windows/platform/MSOxorany.cpp", "windows/tests/MSProtectTests.cpp"}
PENDING_SCRIPT_MODES = {
   "tools/dumpinfo.py", "tools/embed_payload.py", "tools/harden/pe_scrub.py",
   "tools/harden/seal.py", "tools/harden/sync_seal_header.py", "tools/msprotect.py",
   "tools/pe_guard.py", "tools/pe_obfuscate.py", "tools/pe_scrub.py",
}
# Vendored or reference material stays byte-identical to its upstream revision, so
# first-party formatting rules do not apply to it.
VENDORED_PREFIXES = ("third_party/", "docs/re/", "tools/xspyinj/")
STALE_ACTIVE_REFERENCES = {
   "./tools/msdev windows": "the Windows entrypoint is tools/msdev.ps1",
   "MS_PROFILE=strict ./tools/msdev": "the macOS entrypoint is not part of this repository",
}
ADR_HEADER_LINES = ("Status:", "Date:")


def repository_files(root: Path) -> list[str]:
   """Tracked files only: local scratch must not decide whether the gate passes."""
   result = subprocess.run(
      ["git", "ls-files", "--cached", "-z"],
      cwd=root,
      check=True,
      capture_output=True,
   )

   return [entry.decode("utf-8") for entry in result.stdout.split(b"\0") if entry]


def index_modes(root: Path) -> dict[str, int]:
   """Git's index is the only record of the executable bit on a Windows checkout."""
   result = subprocess.run(
      ["git", "ls-files", "--stage", "-z"],
      cwd=root,
      check=True,
      capture_output=True,
   )
   modes: dict[str, int] = {}

   for entry in result.stdout.split(b"\0"):
      if not entry:
         continue

      metadata, relative = entry.decode("utf-8").split("\t", 1)
      modes[relative] = int(metadata.split(" ", 1)[0], 8)

   return modes


def read_optional(path: Path) -> str:
   if not path.exists():
      return ""

   return path.read_text(encoding="utf-8", errors="replace")


def local_markdown_links(source: str) -> list[str]:
   links = re.findall(r"(?<!!)\[[^\]]+\]\(([^)]+)\)", source)
   local: list[str] = []

   for link in links:
      target = link.strip().split("#", 1)[0]
      is_external = re.match(r"^[a-zA-Z][a-zA-Z0-9+.-]*:", target) is not None

      if target and not is_external:
         local.append(target)

   return local


def verify_markdown_links(root: Path, files: list[str]) -> list[str]:
   errors: list[str] = []

   for relative in files:
      if not relative.endswith(".md"):
         continue

      path = root / relative
      source = path.read_text(encoding="utf-8", errors="replace")

      for target in local_markdown_links(source):
         resolved = (path.parent / target).resolve()

         if not resolved.exists():
            errors.append(f"{relative}: broken Markdown link: {target}")

   return errors


def is_mac_implementation(relative: str) -> bool:
   has_implementation_suffix = Path(relative).suffix in IMPLEMENTATION_SUFFIXES

   return has_implementation_suffix and relative.startswith(MAC_IMPLEMENTATION_PREFIXES)


def is_windows_implementation(relative: str) -> bool:
   is_windows_source = relative.startswith(WINDOWS_PREFIX) and Path(relative).suffix == ".cpp"
   is_windows_python_test = relative.startswith(WINDOWS_TEST_PREFIX) and relative.endswith(".py")

   return is_windows_source or is_windows_python_test


def verify_cmake_sources(root: Path, files: list[str]) -> list[str]:
   """Every nested CMake manifest covers the units beside it. The engine is its
   own standalone project, so reading only windows/CMakeLists.txt reported every
   engine unit as unwired. A missing root manifest covers nothing, so a Mac unit
   in a Windows-only tree is reported rather than silently accepted."""
   mac_cmake = read_optional(root / "CMakeLists.txt")
   manifests = [
      (path.parent, read_optional(path))
      for path in sorted((root / "windows").rglob("CMakeLists.txt"))
   ] if (root / "windows").is_dir() else []
   missing: list[str] = []
   skipped: list[str] = []

   for relative in files:
      if is_mac_implementation(relative):
         if relative not in mac_cmake:
            missing.append(relative)
      elif is_windows_implementation(relative):
         path = root / relative
         listed = any(
            path.is_relative_to(directory) and path.relative_to(directory).as_posix() in source
            for directory, source in manifests
         )

         if listed:
            continue
         if relative in PENDING_CMAKE_UNITS:
            skipped.append(relative)
         else:
            missing.append(relative)

   for relative in sorted(skipped):
      print(f"repository consistency warning: CMake target omits implementation unit (pending): {relative}", file=sys.stderr)

   return [f"CMake target omits implementation unit: {relative}" for relative in sorted(missing)]


def verify_shader_root(root: Path, files: list[str]) -> list[str]:
   shader_root_path = root / "engine/shader/shade.metal"

   if not shader_root_path.exists():
      return []

   shader_root = shader_root_path.read_text(encoding="utf-8", errors="replace")
   included = set(re.findall(r'^#include\s+"([^"]+\.metal)"', shader_root, re.MULTILINE))
   modules = {
      Path(relative).name
      for relative in files
      if relative.startswith("engine/shader/MS") and relative.endswith(".metal")
   }
   missing = sorted(modules - included)
   unknown = sorted(included - modules)
   errors = [f"shade.metal omits shader module: {name}" for name in missing]
   errors.extend(f"shade.metal includes untracked shader module: {name}" for name in unknown)

   return errors


def verify_active_documents(root: Path) -> list[str]:
   errors: list[str] = []

   for relative in sorted(ACTIVE_DOCUMENTS):
      path = root / relative

      if not path.exists():
         errors.append(f"{relative}: active document is missing")
         continue

      source = path.read_text(encoding="utf-8", errors="replace")

      for stale, reason in STALE_ACTIVE_REFERENCES.items():
         if stale in source:
            errors.append(f"{relative}: stale reference {stale!r}: {reason}")

   return errors


def verify_decision_records(root: Path, files: list[str]) -> list[str]:
   errors: list[str] = []

   for relative in files:
      is_decision_record = relative.startswith("docs/adr/") and relative.endswith(".md")

      if not is_decision_record:
         continue

      head = (root / relative).read_text(encoding="utf-8", errors="replace").splitlines()[:8]

      for header in ADR_HEADER_LINES:
         if not any(line.startswith(header) for line in head):
            errors.append(f"{relative}: missing {header} line in the decision record header")

   return errors


def verify_entrypoint_references(root: Path, files: list[str]) -> list[str]:
   """Every tools/ path the Windows entrypoint invokes exists, and every action the
   documentation passes to it is one the entrypoint accepts."""
   entrypoint_path = root / WINDOWS_ENTRYPOINT

   if not entrypoint_path.exists():
      return [f"{WINDOWS_ENTRYPOINT}: Windows entrypoint is missing"]

   entrypoint = entrypoint_path.read_text(encoding="utf-8", errors="replace")
   errors: list[str] = []

   for referenced in sorted(set(re.findall(r'"(tools/[\w./-]+)"', entrypoint))):
      if not (root / referenced).exists():
         errors.append(f"{WINDOWS_ENTRYPOINT}: invokes missing script {referenced}")

   action_set = re.search(r'\[ValidateSet\(([^)]*)\)\]\s*\[string\]\$Action', entrypoint)

   if action_set is None:
      return errors + [f"{WINDOWS_ENTRYPOINT}: missing ValidateSet for $Action"]

   actions = set(re.findall(r'"([^"]+)"', action_set.group(1)))
   documented_action = re.compile(r"msdev\.ps1 windows ([\w-]+)")

   for relative in files:
      if not relative.endswith(".md"):
         continue

      source = (root / relative).read_text(encoding="utf-8", errors="replace")

      for action in sorted(set(documented_action.findall(source))):
         if action not in actions:
            errors.append(f"{relative}: documents msdev.ps1 action {action!r}, which the entrypoint rejects")

   return errors


def verify_packager_sources(root: Path) -> list[str]:
   """Every repository path the packager copies into the kit exists. The
   packager's unit test runs against a fixture tree it writes itself, so a
   missing source file is only ever noticed by the real package step without
   this check."""
   packager_path = root / WINDOWS_PACKAGER

   if not packager_path.exists():
      return [f"{WINDOWS_PACKAGER}: Windows packager is missing"]

   packager = packager_path.read_text(encoding="utf-8", errors="replace")
   errors: list[str] = []

   for referenced in sorted(set(re.findall(r'root / "([^"]+)"', packager))):
      is_generated_output = referenced == PACKAGER_OUTPUT_DIRECTORY

      if not is_generated_output and not (root / referenced).exists():
         errors.append(f"{WINDOWS_PACKAGER}: copies missing repository path {referenced}")

   return errors


def verify_archive_banners(root: Path, files: list[str]) -> list[str]:
   errors: list[str] = []

   for relative in files:
      if not relative.startswith("docs/archive/") or relative == "docs/archive/README.md":
         continue

      source = (root / relative).read_text(encoding="utf-8", errors="replace")

      if "Historical document" not in source[:400]:
         errors.append(f"{relative}: missing historical-document banner")

   return errors


def verify_text_endings(root: Path, files: list[str]) -> list[str]:
   errors: list[str] = []

   for relative in files:
      # Vendored sources stay byte-identical to their upstream revision, so
      # first-party formatting rules do not apply to them.
      if relative.startswith(VENDORED_PREFIXES):
         continue

      path = root / relative

      try:
         data = path.read_bytes()
         data.decode("utf-8")
      except UnicodeDecodeError:
         continue

      if not data.endswith(b"\n"):
         if relative in PENDING_TEXT_ENDINGS:
            print(f"repository consistency warning: missing final newline (pending): {relative}", file=sys.stderr)
         else:
            errors.append(f"{relative}: missing final newline")
      elif data.endswith(b"\n\n"):
         if relative in PENDING_TEXT_ENDINGS:
            print(f"repository consistency warning: extra empty line at end of file (pending): {relative}", file=sys.stderr)
         else:
            errors.append(f"{relative}: extra empty line at end of file")

   return errors


def verify_script_modes(root: Path, files: list[str]) -> list[str]:
   """A Windows filesystem carries no executable bit, so the check reads the
   mode git will commit there; elsewhere the working tree mode is the one that
   runs."""
   checkout_has_no_mode_bit = os.name == "nt"
   modes = index_modes(root) if checkout_has_no_mode_bit else {}
   errors: list[str] = []

   for relative in files:
      is_script_path = relative.startswith("build/") or relative.startswith("tools/")

      if not is_script_path:
         continue

      path = root / relative

      if path.is_dir():
         continue

      try:
         first_line = path.read_text(encoding="utf-8", errors="replace").partition("\n")[0]
      except UnicodeDecodeError:
         continue

      is_script = first_line.startswith("#!")

      if not is_script:
         continue

      if checkout_has_no_mode_bit:
         if relative not in modes:
            continue

         is_executable = (modes[relative] & 0o111) != 0
      else:
         is_executable = (path.stat().st_mode & 0o111) != 0

      if not is_executable:
         if relative in PENDING_SCRIPT_MODES:
            print(f"repository consistency warning: script is not executable (pending): {relative}", file=sys.stderr)
         else:
            errors.append(f"{relative}: script is not executable")

   return errors


def verify_tracked_outputs(files: list[str]) -> list[str]:
   tracked: list[str] = []

   for relative in files:
      is_build_directory = relative.startswith(FORBIDDEN_TRACKED_PREFIXES)
      is_build_product = Path(relative).suffix in FORBIDDEN_TRACKED_SUFFIXES
      is_vendored = relative.startswith("third_party/")

      if relative in ALLOWED_TRACKED_OUTPUTS:
         continue
      if relative in PENDING_KEY_ROTATION:
         print(f"repository consistency warning: key material is tracked; rotate and remove it: {relative}", file=sys.stderr)
         continue
      if is_build_directory or (is_build_product and not is_vendored):
         tracked.append(relative)

   return [f"generated output is tracked: {relative}" for relative in sorted(tracked)]


def main() -> int:
   parser = argparse.ArgumentParser()
   parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parent.parent)
   arguments = parser.parse_args()
   root = arguments.root.resolve()
   tracked = repository_files(root)
   # A tracked file can be deleted in the working tree before the deletion is
   # staged; the content checks below only read files that still exist.
   files = [relative for relative in tracked if (root / relative).is_file()]
   errors: list[str] = []

   errors.extend(verify_tracked_outputs(tracked))
   errors.extend(verify_markdown_links(root, files))
   errors.extend(verify_cmake_sources(root, files))
   errors.extend(verify_shader_root(root, files))
   errors.extend(verify_active_documents(root))
   errors.extend(verify_decision_records(root, files))
   errors.extend(verify_entrypoint_references(root, files))
   errors.extend(verify_packager_sources(root))
   errors.extend(verify_archive_banners(root, files))
   errors.extend(verify_text_endings(root, files))
   errors.extend(verify_script_modes(root, files))

   if errors:
      for error in errors:
         print(f"repository consistency error: {error}", file=sys.stderr)

      return 1

   markdown_count = sum(relative.endswith(".md") for relative in files)
   implementation_count = sum(
      is_mac_implementation(relative) or is_windows_implementation(relative)
      for relative in files
   )
   print(
      f"Repository consistency verified: {len(files)} repository files, "
      f"{markdown_count} Markdown documents, {implementation_count} implementation units"
   )

   return 0


if __name__ == "__main__":
   raise SystemExit(main())
