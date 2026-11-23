from pathlib import Path
folder = Path("reports/audit")
folder.mkdir(parents=True, exist_ok=True)
files = sorted(p for p in folder.glob("*.md") if p.name != "AUDIT.md")
parts = ["# PrismShade audit, consolidated\n",
         "Generated from reports/audit/*.md. Each section is one auditor's report, unedited.\n"]
for path in files:
    parts.append(f"\n\n---\n\n## {path.stem}\n\n")
    parts.append(path.read_text(encoding="utf-8", errors="replace"))
(folder / "AUDIT.md").write_text("".join(parts), encoding="utf-8")
print(f"AUDIT.md written from {len(files)} report(s): " + ", ".join(p.stem for p in files))
