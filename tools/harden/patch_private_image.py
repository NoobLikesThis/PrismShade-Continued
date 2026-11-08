"""Move the manual map from a section view to private committed memory.

A MEM_MAPPED executable region inside a process that never loaded that image
from disk is a structural tell: module enumeration does not explain it, the
region has a section object behind it, and its VAD type differs from every
ordinary allocation the target owns.  A private commit looks like any other
allocation: no section, no image, nothing to enumerate.

The image, the stub page and the data page all live inside the one private
region, exactly as they did inside the view, so nothing downstream moves.
Freeing switches from NtUnmapViewOfSection to VirtualFreeEx.
"""

import pathlib

NL = b"<NL>"


def patch(relative, edits):
    path = pathlib.Path(relative)
    data = path.read_bytes()
    newline = b"\r\n" if b"\r\n" in data[:4000] else b"\n"
    for old, new in edits:
        old_bytes = old.replace(NL, newline)
        new_bytes = new.replace(NL, newline)
        if new_bytes in data and old_bytes not in data:
            continue
        if old_bytes not in data:
            raise SystemExit(f"{relative}: anchor not found: {old[:80]!r}")
        data = data.replace(old_bytes, new_bytes, 1)
    path.write_bytes(data)
    print(f"patched {relative}")


patch(
    "windows/loaders/MSManualMap.cpp",
    [
        # ── allocate private memory instead of mapping a section view ────────
        (
            b"""      HANDLE rawSection = nullptr;
      LARGE_INTEGER sectionSize{};
      sectionSize.QuadPart = static_cast<LONGLONG>(viewSizeTotal);
      LONG status = nt::NtCreateSection(&rawSection, SECTION_ALL_ACCESS, nullptr,
         &sectionSize, PAGE_EXECUTE_READWRITE, SEC_COMMIT, nullptr);
      if (!nt::succeeded(status) || !rawSection) {
         log("MANUALMAP section-create-failed status=0x%lx\\n", static_cast<unsigned long>(status));
         return false;
      }
      Handle section(rawSection);
<NL>
      // Map with the section's maximum so execute can be granted per page
      // later.  The whole view is downgraded to RW immediately below; it is
      // never left RWX for more than the mapping call itself.
      void *view = nullptr;   // kernel-chosen base: no fixed-base fingerprint
      SIZE_T viewSize = 0;
      status = nt::NtMapViewOfSection(section.get(), process, &view,
         0, 0, nullptr, &viewSize, 2 /*ViewUnmap*/, 0, PAGE_EXECUTE_READWRITE);
      if (!nt::succeeded(status) || !view) {
         // preferred base busy — let the kernel choose
         view = nullptr;
         viewSize = 0;
         status = nt::NtMapViewOfSection(section.get(), process, &view,
            0, 0, nullptr, &viewSize, 2 /*ViewUnmap*/, 0, PAGE_EXECUTE_READWRITE);
      }
      if (!nt::succeeded(status) || !view) {
         log("MANUALMAP map-failed status=0x%lx\\n", static_cast<unsigned long>(status));
         return false;
      }
      remoteBase = view;
      mappedNow = true;
      const SIZE_T mappedSize = viewSize ? viewSize : viewSizeTotal;
      // Drop the execute bit for the setup phase; per-section rights are
      // restored only after the image is fully written.
      protect_remote(process, remoteBase, mappedSize, PAGE_READWRITE);
      log("MANUALMAP mapped remote-base=%p size=%llu\\n", remoteBase,
         static_cast<unsigned long long>(mappedSize));""",
            b"""      // Private commit, not a section view.  A MEM_MAPPED executable region in
      // a process that never loaded that image from disk is a structural tell:
      // it has a section object behind it and a VAD type that no ordinary
      // allocation in the target shares.  Private pages look like the target's
      // own memory, and nothing here can be enumerated as an image.
      void *view = VirtualAllocEx(process, nullptr, viewSizeTotal,
         MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
      if (view == nullptr) {
         log("MANUALMAP alloc-failed error=%lu\\n", GetLastError());
         return false;
      }
      remoteBase = view;
      mappedNow = true;
      log("MANUALMAP mapped private-base=%p size=%lu\\n", remoteBase,
         static_cast<unsigned long>(viewSizeTotal));""",
        ),
        # ── every teardown frees private memory instead of a view ────────────
        (
            b"""   const auto bail = [&]() -> bool {
      if (mappedNow) nt::NtUnmapViewOfSection(process, remoteBase);
      return false;
   };""",
            b"""   const auto bail = [&]() -> bool {
      if (mappedNow) VirtualFreeEx(process, remoteBase, 0, MEM_RELEASE);
      return false;
   };""",
        ),
        (
            b"      if (kDropViewOnFailure && mappedNow) nt::NtUnmapViewOfSection(process, remoteBase);",
            b"      if (kDropViewOnFailure && mappedNow) VirtualFreeEx(process, remoteBase, 0, MEM_RELEASE);",
        ),
        (
            b"      if (!mappedNow) nt::NtUnmapViewOfSection(process, remoteBase);",
            b"      if (!mappedNow) VirtualFreeEx(process, remoteBase, 0, MEM_RELEASE);",
        ),
    ],
)

print("manual map now commits private memory in the target")
