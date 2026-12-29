"""Package the Windows PrismShade overlay and diagnostic controls under out/."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct
import zipfile


def check_x64_image(path):
   data = path.read_bytes()
   if len(data) < 64 or data[:2] != b"MZ":
      raise ValueError(f"Missing DOS image header: {path}")
   offset = struct.unpack_from("<I", data, 60)[0]
   if offset + 26 > len(data) or data[offset:offset + 4] != b"PE\0\0":
      raise ValueError(f"Missing PE image header: {path}")
   machine = struct.unpack_from("<H", data, offset + 4)[0]
   optional = struct.unpack_from("<H", data, offset + 24)[0]
   if machine != 0x8664 or optional != 0x20B:
      raise ValueError(f"Expected an AMD64 PE32+ image: {path}")


def package_windows(root, build):
   metadata = json.loads((build / "windows-kit.json").read_text(encoding="utf-8"))
   overlay = metadata["overlay_executable"]
   if overlay not in ("overlay.exe", "eurotrucks2.exe"):
      raise ValueError("Unexpected Windows overlay filename")
   nvidia = overlay == "eurotrucks2.exe"
   kit_name = "PrismShade-Windows-NVIDIA-Test-x64" if nvidia else "PrismShade-Windows-Test-x64"
   names = ("injector.exe", overlay, "PrismShadeRuntime.dll",
      "prismshade-injector.exe", "prismshade-depth.exe", "prismshade-depth-host.exe",
      "PrismShadeLoaderControl.dll", "PrismShadeLoaderReject.dll", "PrismShade.addon",
      "PrismShadeEngine.dll")
   # The stub the depth supervisor maps, the producer the mapper delivers and
   # the offline renderer the Captures page runs. They are optional in fixture
   # kits; a real build produces all three in the artifacts folder.
   for extra in ("PrismShadeDepthStub.dll", "PrismShadeProducer.dll", "prismshade-render.exe"):
      if (build / extra).is_file():
         names = names + (extra,)
   for name in names:
      check_x64_image(build / name)
   output = root / "out" / ("windows-nvidia-test" if nvidia else "windows-test")
   if output.exists():
      shutil.rmtree(output)
   output.mkdir(parents=True)
   for name in names:
      shutil.copy2(build / name, output / name)

   # The engine config, starter effects, fonts and licence texts are part of a
   # working kit, not optional extras.
   assets = root / "windows/assets"
   asset_files = []
   for name in ("PrismShadeEngine.ini", "PrismShadePreset.ini"):
      shutil.copy2(assets / name, output / name)
      asset_files.append(name)
   for folder in ("prismshade-shaders", "fonts", "licenses"):
      source = assets / folder
      if not source.is_dir():
         raise ValueError(f"Missing asset folder: {source}")
      for path in sorted(source.rglob("*")):
         if not path.is_file():
            continue
         relative = path.relative_to(assets).as_posix()
         destination = output / relative
         destination.parent.mkdir(parents=True, exist_ok=True)
         shutil.copy2(path, destination)
         asset_files.append(relative)
   for script in ("test-depth.ps1", "observe-roblox.cmd", "test-manual.cmd", "test-loader.cmd"):
      shutil.copy2(root / "windows" / script, output / script)
   instructions = (root / "windows/TESTING.md").read_text(encoding="utf-8").replace("overlay.exe", overlay)
   if nvidia:
      instructions = """# NVIDIA Game Filters filename experiment

This kit already includes `eurotrucks2.exe`. Do not rename files or mix kits.

1. Open `injector.exe` and keep its live console open.
2. Open Roblox and wait for **Open eurotrucks2.exe** in that console.
3. Open `eurotrucks2.exe` from this kit. It connects and follows the Roblox window.

Then open NVIDIA Game Filters and toggle a clear color filter on/off. It must change the
live Roblox image. If NVIDIA targets Roblox instead of the overlay, Ctrl+Home enables
overlay input/focus; retry the menu, then Ctrl+Home returns to click-through.
This interaction needs a live Windows test. Check clicks, resize and minimize/restore.

The Euro Truck Simulator 2 label only identifies NVIDIA's detected profile. Record actual
filter output separately, with app/driver versions, filter names, screenshots and logs.
The current log folder is printed in the injector console.

""" + instructions
   (output / "README.md").write_text(instructions, encoding="utf-8")
   shutil.copy2(root / "LICENSE", output / "LICENSE")
   shutil.copy2(root / "third_party/minhook/LICENSE.txt", output / "MinHook-LICENSE.txt")
   shutil.copy2(root / "third_party/reshadefx/LICENSE.md", output / "FX-Compiler-LICENSE.md")
   shutil.copy2(root / "third_party/imgui-docking/LICENSE.txt", output / "ImGui-LICENSE.txt")
   shutil.copy2(root / "THIRD-PARTY-NOTICES.md", output / "THIRD-PARTY-NOTICES.md")
   packaged = (*names, "test-depth.ps1", "observe-roblox.cmd", "test-manual.cmd", "test-loader.cmd", "README.md", "LICENSE",
      "THIRD-PARTY-NOTICES.md", "MinHook-LICENSE.txt", "FX-Compiler-LICENSE.md", "ImGui-LICENSE.txt", *asset_files)
   manifest = {
      "name": "PrismShade Windows NVIDIA filename test kit" if nvidia else "PrismShade Windows test kit",
      "architecture": "AMD64",
      "build": "local",
      "overlay_executable": overlay,
      "nvidia_filter_validation": "Experimental filename; NVIDIA recognition, filter output and depth support are unverified." if nvidia else "Not a filename experiment.",
      "scope": f"Own D3D11 effect engine and diagnostic controls; overlay {overlay}",
      "startup": f"Start the kit with the launcher, or open injector.exe and keep its console live. The renderer opens automatically for the selected game; open {overlay} to retry. Closing the controller stops the session.",
      "quit_diagnostics": "observe-roblox.cmd uses injector.exe --observe with no loading or startup registration; target exit codes and capture setup stages are logged.",
      "fixture_diagnostics": "Double-click test-manual.cmd after closing other sessions. Timestamped depth-host logs identify stage, graphics/Windows failures, child PIDs, the targeted status-window shutdown request and decimal/hex exit codes. Injector logs record observed console-control events.",
      "control_protocol": "PSC1 v1: fixed 72-byte account/session-local control packets; creation identities and peer image checks.",
      "setup": f"The tray Configure PrismShade action opens {overlay} --setup; ordinary launches never open the colored preview.",
      "runtime_validation": "Consult tester logs; cross-compilation does not verify Windows execution.",
      "minhook_revision": "c3fcafdc10146beb5919319d0683e44e3c30d537",
      "engine": "PrismShadeEngine.dll",
      "menu_addon": "PrismShade.addon is loaded by the PrismShade engine inside the overlay process.",
      "sha256": {name: hashlib.sha256((output / name).read_bytes()).hexdigest() for name in packaged},
   }
   (output / "manifest.json").write_text(json.dumps(manifest, indent=3) + "\n", encoding="utf-8")
   archive = root / "out" / f"{kit_name}.zip"
   with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED) as package:
      for name in (*packaged, "manifest.json"):
         package.write(output / name, f"{kit_name}/{name}")
   with zipfile.ZipFile(archive) as package:
      if package.testzip() is not None:
         raise ValueError("Windows test archive failed its integrity check")
   digest = hashlib.sha256(archive.read_bytes()).hexdigest()
   archive.with_suffix(".zip.sha256").write_text(f"{digest}  {archive.name}\n", encoding="utf-8")
   print(f"Windows test kit: {archive}")
   print(f"SHA256: {digest}")
   return archive


def main():
   parser = argparse.ArgumentParser(description=__doc__)
   parser.add_argument("--build", required=True, type=Path)
   arguments = parser.parse_args()
   package_windows(Path(__file__).resolve().parent.parent, arguments.build)


if __name__ == "__main__":
   main()
