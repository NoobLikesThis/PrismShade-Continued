"""Guard every small vector-return entry in the pinned ReShade ImGui table."""

from pathlib import Path
import re


root = Path(__file__).resolve().parent.parent
header = (root / "third_party/reshade-api/reshade_overlay.hpp").read_text()
table = header.split("using imgui_function_table =", 1)[0]
required = set(re.findall(r"ImVec2\s*\(\*(\w+)\)", table))
adapted = re.findall(r"X\((\w+)\)", (root / "windows/addon/MSImGuiVec2Returns.h").read_text())
if not required or required != set(adapted) or len(adapted) != len(set(adapted)):
   raise RuntimeError(f"ImGui vector-return ABI coverage differs: missing={required - set(adapted)}, extra={set(adapted) - required}")
print(f"PASS: all {len(required)} ReShade ImGui vector-return functions are adapted")
