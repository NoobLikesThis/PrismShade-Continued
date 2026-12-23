// Loader-based delivery: load the runtime as a normal module, not a private
// image.  The manual map (MSManualMap.cpp) leaves an image the loader has never
// heard of; every variant of it has been terminated by the client a few seconds
// after a successful map.  This path instead makes the load legitimate and hides
// only the evidence of the load event.
//
// The sequence is the reference project's (rlbxldr: injector.cpp, thread.cpp,
// main.cpp):
//   1. find ntdll's DLL-notification list by registering a local callback, then
//      rebasing the cookie's list head RVA onto the target's ntdll
//   2. unlink every entry in the target's list, so no registered callback --
//      the client's own load monitor among them -- receives the load event
//   3. overwrite the destination of the client's NtCreateSection hook with a
//      raw syscall stub, so section creation is not observed or rewritten
//   4. start LoadLibraryA on one of the target's own thread-pool workers
//      through NtSetIoCompletion (see MSTpDispatch.cpp)
//   5. wait for the module in the loader's module list, then put the list and
//      the hook bytes back
//
// The payload ships sealed (tools/harden/seal.py), so a plain LoadLibrary cannot
// read it.  It is unsealed here and written to a private temp file, which is the
// file that gets loaded.

#include "MSLoaderInject.h"

#include "MSSeal.h"
#include "MSTpDispatch.h"
#include "MSManualMap.h"

#include <tlhelp32.h>
#include <winternl.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <iterator>
#include <vector>
#include "MSApiResolve.h"

namespace prismshade::windows {

// Defined in MSNtSyscall.cpp beside the resolved syscall stubs.
namespace nt { bool create_section_ssn(std::uint32_t *ssn); }
// Defined in MSManualMap.cpp beside the private-file primitives.
bool write_handoff_record(const std::filesystem::path &path, const void *data, std::size_t size);

namespace {

constexpr int kMaxNotificationEntries = 64;

// MV ships no PEB tampering that its strings name.  Its delivery names
// ZwSetIoCompletion (a pool worker, the same primitive used here), it lists
// ntdll only among the modules it looks up at runtime, and every hook it
// announces lives inside PrismShade - "PrismShade runtime constructor hook
// installed", "PrismShade open_overlay hook installed" - never in the client.
// Ours also unlinks the client's DLL-notification list and rewrites the stub
// behind its NtCreateSection hook; both are writes into the client's own loader
// state, and every run that did them ended at 0xC0000005.  Kept behind a
// switch so the two postures can be measured, default off.
constexpr bool kMuteLoaderNotifications = false;

// A loader-notification entry begins with its list links; the callback pointer
// follows.  Only the links matter here.
struct SavedEntry {
   std::uint64_t address = 0;
   std::uint64_t forward = 0;
   std::uint64_t backward = 0;
};

void CALLBACK empty_notification(ULONG, PVOID, PVOID) {}

using RegisterNotification = NTSTATUS(NTAPI *)(ULONG, PVOID, PVOID, PVOID *);
using UnregisterNotification = NTSTATUS(NTAPI *)(PVOID);

bool read_remote(HANDLE process, std::uint64_t address, void *buffer, std::size_t size)
{
   SIZE_T got = 0;
   if (address == 0 || buffer == nullptr || size == 0) return false;
   return ReadProcessMemory(process, reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(address)),
             buffer, size, &got)
      && got == size;
}

bool write_remote(HANDLE process, std::uint64_t address, const void *buffer, std::size_t size)
{
   SIZE_T written = 0;
   if (address == 0 || buffer == nullptr || size == 0) return false;
   return WriteProcessMemory(process, reinterpret_cast<LPVOID>(static_cast<std::uintptr_t>(address)),
             buffer, size, &written)
      && written == size;
}

bool protect_remote(HANDLE process, std::uint64_t address, std::size_t size, DWORD protection,
   DWORD *previous)
{
   DWORD ignored = 0;
   return VirtualProtectEx(process, reinterpret_cast<LPVOID>(static_cast<std::uintptr_t>(address)),
             size, protection, previous ? previous : &ignored)
      != FALSE;
}

std::uintptr_t remote_module_base(DWORD pid, const wchar_t *name)
{
   const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
   if (snapshot == INVALID_HANDLE_VALUE) return 0;

   MODULEENTRY32W module{};
   module.dwSize = sizeof(module);
   std::uintptr_t base = 0;
   if (Module32FirstW(snapshot, &module)) {
      do {
         if (_wcsicmp(module.szModule, name) == 0) {
            base = reinterpret_cast<std::uintptr_t>(module.modBaseAddr);
            break;
         }
      } while (Module32NextW(snapshot, &module));
   }
   CloseHandle(snapshot);
   return base;
}

std::uintptr_t remote_export(HANDLE process, std::uintptr_t base, const char *name)
{
   if (base == 0 || name == nullptr) return 0;

   IMAGE_DOS_HEADER dos{};
   if (!read_remote(process, base, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE) return 0;

   IMAGE_NT_HEADERS nt{};
   if (!read_remote(process, static_cast<std::uint64_t>(base) + dos.e_lfanew, &nt, sizeof(nt))) return 0;

   const auto &directory = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
   if (directory.VirtualAddress == 0 || directory.Size == 0) return 0;

   IMAGE_EXPORT_DIRECTORY exports{};
   if (!read_remote(process, static_cast<std::uint64_t>(base) + directory.VirtualAddress, &exports,
          sizeof(exports)))
      return 0;

   // Counts come out of the target's own headers.  Anything past a sane export
   // table is refused before a vector is sized by it.
   if (exports.NumberOfNames > 4096 || exports.NumberOfFunctions > 4096) return 0;

   std::vector<DWORD> names(exports.NumberOfNames);
   std::vector<WORD> ordinals(exports.NumberOfNames);
   std::vector<DWORD> functions(exports.NumberOfFunctions);
   if (names.empty() || ordinals.empty() || functions.empty()) return 0;

   if (!read_remote(process, static_cast<std::uint64_t>(base) + exports.AddressOfNames, names.data(),
          names.size() * sizeof(DWORD))
      || !read_remote(process, static_cast<std::uint64_t>(base) + exports.AddressOfNameOrdinals,
         ordinals.data(), ordinals.size() * sizeof(WORD))
      || !read_remote(process, static_cast<std::uint64_t>(base) + exports.AddressOfFunctions,
         functions.data(), functions.size() * sizeof(DWORD)))
      return 0;

   char buffer[256]{};
   for (std::size_t index = 0; index < names.size(); ++index) {
      if (!read_remote(process, static_cast<std::uint64_t>(base) + names[index], buffer,
             sizeof(buffer) - 1))
         continue;
      if (std::strcmp(buffer, name) != 0) continue;

      const WORD ordinal = ordinals[index];
      if (ordinal >= functions.size()) return 0;
      return static_cast<std::uintptr_t>(base) + functions[ordinal];
   }
   return 0;
}

// The cookie handed back by LdrRegisterDllNotification *is* the entry inserted
// into the list, so its first field is the list's Flink.  Reading it before
// unregistering gives the head's address in this process; the RVA then points at
// the same list inside the target.
bool local_notification_head(std::uintptr_t &head)
{
   const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
   if (!ntdll) return false;

   const auto registerFn =
      reinterpret_cast<RegisterNotification>(reinterpret_cast<void *>(
         GetProcAddress(ntdll, "LdrRegisterDllNotification")));
   const auto unregisterFn =
      reinterpret_cast<UnregisterNotification>(reinterpret_cast<void *>(
         GetProcAddress(ntdll, "LdrUnregisterDllNotification")));
   if (!registerFn || !unregisterFn) return false;

   PVOID cookie = nullptr;
   if (registerFn(0, reinterpret_cast<PVOID>(empty_notification), nullptr, &cookie) < 0
      || cookie == nullptr)
      return false;

   head = *reinterpret_cast<std::uintptr_t *>(cookie);
   unregisterFn(cookie);
   return head != 0;
}

bool unlink_notifications(HANDLE process, std::uint64_t head, std::vector<SavedEntry> &saved)
{
   std::uint64_t first = 0;
   if (!read_remote(process, head, &first, sizeof(first))) return false;

   std::uint64_t cursor = first;
   int guard = 0;
   while (cursor != head && cursor != 0 && guard++ < kMaxNotificationEntries) {
      SavedEntry entry{};
      entry.address = cursor;
      if (!read_remote(process, cursor, &entry.forward, sizeof(entry.forward))
         || !read_remote(process, cursor + 8, &entry.backward, sizeof(entry.backward)))
         return false;
      saved.push_back(entry);
      cursor = entry.forward;
      if (cursor == first) break; // corrupt list: stop instead of spinning
   }

   // Re-link around every entry, then leave the head pointing at itself.
   for (const SavedEntry &entry : saved) {
      if (!write_remote(process, entry.backward, &entry.forward, sizeof(entry.forward))
         || !write_remote(process, entry.forward + 8, &entry.backward, sizeof(entry.backward)))
         return false;
   }
   return write_remote(process, head, &head, sizeof(head))
      && write_remote(process, head + 8, &head, sizeof(head));
}

bool restore_notifications(HANDLE process, std::uint64_t head,
   const std::vector<SavedEntry> &saved)
{
   if (saved.empty()) return true;
   // The client keeps running while the list is unlinked.  An entry it
   // registered or removed in that window makes the saved links stale, and
   // writing them back would either restore a freed entry or orphan a new one.
   // Re-read the head and every saved link first, and refuse on any mismatch.
   std::uint64_t headForward = 0;
   std::uint64_t headBackward = 0;
   if (!read_remote(process, head, &headForward, sizeof(headForward))
      || !read_remote(process, head + 8, &headBackward, sizeof(headBackward))
      || headForward != head || headBackward != head) {
      std::fprintf(stderr, "LOADER restore-refused head-changed\n");
      return false;
   }
   for (std::size_t index = 0; index < saved.size(); ++index) {
      SavedEntry now{};
      if (!read_remote(process, saved[index].address, &now.forward, sizeof(now.forward))
         || !read_remote(process, saved[index].address + 8, &now.backward,
            sizeof(now.backward))
         || now.forward != saved[index].forward || now.backward != saved[index].backward) {
         std::fprintf(stderr, "LOADER restore-refused entry=%zu\n", index);
         return false;
      }
   }
   for (const SavedEntry &entry : saved) {
      if (!write_remote(process, entry.address, &entry.forward, sizeof(entry.forward))
         || !write_remote(process, entry.address + 8, &entry.backward,
            sizeof(entry.backward)))
         return false;
   }
   const std::uint64_t first = saved.front().address;
   const std::uint64_t last = saved.back().address;
   return write_remote(process, head, &first, sizeof(first))
      && write_remote(process, head + 8, &last, sizeof(last));
}

// The client's NtCreateSection is a jump into a hook.  Rewriting the export
// itself is visible; rewriting the hook's own body is what the reference does, so
// the same call is copied here byte for byte - with the syscall number resolved
// from the on-disk ntdll instead of one remembered from a single Windows build.
std::vector<std::uint8_t> clean_section_stub()
{
   std::uint32_t ssn = 0;
   if (!nt::create_section_ssn(&ssn)) return {};
   std::vector<std::uint8_t> stub = {
      0x49, 0x89, 0xCA,             // mov r10, rcx
      0xB8, 0x00, 0x00, 0x00, 0x00, // mov eax, ssn  (NtCreateSection)
      0x0F, 0x05,                   // syscall
      0xC3                          // ret
   };
   std::memcpy(stub.data() + 4, &ssn, sizeof(ssn));
   return stub;
}

bool neutralise_section_hook(HANDLE process, std::uintptr_t ntdllBase,
   std::uint64_t &hookedAt, std::vector<std::uint8_t> &original)
{
   hookedAt = 0;
   const std::uintptr_t createSection = remote_export(process, ntdllBase, "NtCreateSection");
   if (createSection == 0) return false;

   std::uint8_t prolog[6]{};
   if (!read_remote(process, createSection, prolog, sizeof(prolog))) return false;

   std::uint64_t target = 0;
   if (prolog[0] == 0xE9) {
      std::int32_t displacement = 0;
      std::memcpy(&displacement, prolog + 1, sizeof(displacement));
      target = createSection + 5 + displacement;
   } else if (prolog[0] == 0xFF && prolog[1] == 0x25) {
      std::int32_t displacement = 0;
      std::memcpy(&displacement, prolog + 2, sizeof(displacement));
      const std::uint64_t slot = createSection + 6 + displacement;
      if (!read_remote(process, slot, &target, sizeof(target))) return false;
   } else if (prolog[0] == 0x48 && prolog[1] == 0xB8) {
      if (!read_remote(process, createSection + 2, &target, sizeof(target))) return false;
   } else {
      // Already a clean stub: nothing intercepts the call.
      return true;
   }

   if (target == 0) return false;
   const std::vector<std::uint8_t> clean = clean_section_stub();
   if (clean.empty()) {
      std::fprintf(stderr, "LOADER section-ssn-unresolved\n");
      return false;
   }
   original.assign(clean.size(), 0);
   if (!read_remote(process, target, original.data(), original.size())) return false;
   if (std::memcmp(original.data(), clean.data(), clean.size()) == 0) return true;

   DWORD previous = 0;
   if (!protect_remote(process, target, clean.size(), PAGE_EXECUTE_READWRITE, &previous))
      return false;
   const bool written = write_remote(process, target, clean.data(), clean.size());
   DWORD ignored = 0;
   protect_remote(process, target, clean.size(), previous, &ignored);
   if (written) hookedAt = target;
   return written;
}

// The client already has the system dxgi.dll by the time we arrive, and a module
// check by base name cannot tell that one from the file we asked for.  The full
// path is the only honest answer, and MV ships the same check - their text for a
// mismatch is "Windows loaded the system dxgi.dll instead of PrismShade".
std::wstring remote_module_path(DWORD pid, const wchar_t *name)
{
   const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
   if (snapshot == INVALID_HANDLE_VALUE) return {};

   MODULEENTRY32W module{};
   module.dwSize = sizeof(module);
   std::wstring found;
   if (Module32FirstW(snapshot, &module)) {
      do {
         if (_wcsicmp(module.szModule, name) == 0) {
            found = module.szExePath;
            break;
         }
      } while (Module32NextW(snapshot, &module));
   }
   CloseHandle(snapshot);
   return found;
}

// The payload ships sealed; LoadLibrary needs a real PE on disk.  Unsealing into
// a private temp directory keeps the sealed blob as the only shipped artefact.
bool prepare_loadable_image(DWORD pid, const std::filesystem::path &source,
   std::filesystem::path &output, std::wstring *stage)
{
   std::ifstream input(source, std::ios::binary);
   if (!input) {
      if (stage) *stage = L"image-open";
      return false;
   }
   std::vector<std::uint8_t> image((std::istreambuf_iterator<char>(input)),
      std::istreambuf_iterator<char>());
   if (image.empty()) {
      if (stage) *stage = L"image-empty";
      return false;
   }

   const std::size_t originalBytes = image.size();
   if (!unseal_payload(image)) {
      if (stage) *stage = L"image-unseal";
      return false;
   }
   if (image.size() == originalBytes) {
      // A plain PE: PrismShade and any other foreign DLL.  Nothing has to be
      // reconstructed, so load the file where it already sits instead of
      // dropping a copy in temp - one artefact on disk, and no dependence on
      // being allowed to write a DLL out of the user's temp folder.
      output = source;
      return true;
   }

   wchar_t directory[MAX_PATH]{};
   if (GetTempPathW(MAX_PATH, directory) == 0) {
      if (stage) *stage = L"temp-path";
      return false;
   }
   const std::filesystem::path folder =
      std::filesystem::path(directory) / (L"ps-loader-" + std::to_wstring(pid));
   std::error_code ignored;
   std::filesystem::create_directories(folder, ignored);
   if (!std::filesystem::exists(folder)) {
      if (stage) *stage = L"temp-folder";
      return false;
   }

   output = folder / source.filename();
   // The image is LoadLibrary'd from here, and %TEMP% is writable by every
   // process of this user: it is written as a private file (MSManualMap.cpp)
   // so the loader opens exactly what this process wrote.
   if (!write_handoff_record(output, image.data(), image.size())) {
      if (stage) *stage = L"image-write";
      return false;
   }
   return true;
}

} // namespace

bool loader_inject(DWORD pid, const std::filesystem::path &dllPath, std::wstring *stage)
{
   const auto fail = [stage](const wchar_t *tag) {
      if (stage) *stage = tag;
      return false;
   };

   if (pid == 0) return fail(L"pid");

   std::filesystem::path imagePath;
   if (!prepare_loadable_image(pid, dllPath, imagePath, stage)) return false;

   // A staged copy belongs to this call and is deleted when it ends; the file
   // the caller passed is never touched.
   struct StagedImage {
      std::filesystem::path file;
      std::filesystem::path folder;
      ~StagedImage()
      {
         if (file.empty()) return;
         std::error_code ignored;
         if (!std::filesystem::remove(file, ignored))
            std::fprintf(stderr, "LOADER staged-image-in-use path=%ls\n", file.c_str());
         std::filesystem::remove(folder, ignored);
      }
   } staged;
   if (imagePath != dllPath) {
      staged.file = imagePath;
      staged.folder = imagePath.parent_path();
   }

   Handle processHandle(OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE
         | PROCESS_QUERY_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_DUP_HANDLE,
      FALSE, pid));
   if (!processHandle) return fail(L"open-process");
   const HANDLE process = processHandle.get();

   const std::uintptr_t ntdllBase = remote_module_base(pid, L"ntdll.dll");
   if (ntdllBase == 0) return fail(L"ntdll");

   std::vector<SavedEntry> saved;
   std::uint64_t notificationHead = 0;
   bool listMuted = false;
   if (kMuteLoaderNotifications) {
      std::uintptr_t localHead = 0;
      if (local_notification_head(localHead)) {
         const auto localNtdll =
            reinterpret_cast<std::uintptr_t>(GetModuleHandleW(L"ntdll.dll"));
         notificationHead = static_cast<std::uint64_t>(ntdllBase + (localHead - localNtdll));
         listMuted = unlink_notifications(process, notificationHead, saved);
         // A mid-list read failure leaves part of the list unlinked while
         // unlink_notifications reports false.  Put the saved links back so the
         // client's own callbacks are never left partially unregistered.
         if (!listMuted && !saved.empty()
             && restore_notifications(process, notificationHead, saved)) {
            saved.clear();
         }
      }
   }

   std::uint64_t hookedAt = 0;
   std::vector<std::uint8_t> hookBytes;
   if (kMuteLoaderNotifications) neutralise_section_hook(process, ntdllBase, hookedAt, hookBytes);
   std::fprintf(stderr, "LOADER tamper=%s\n", kMuteLoaderNotifications ? "notifications" : "none");

   const std::uintptr_t kernel32Base = remote_module_base(pid, L"kernel32.dll");
   const std::uintptr_t loadLibrary =
      kernel32Base ? remote_export(process, kernel32Base, "LoadLibraryA") : 0;
   const std::uintptr_t getLastError =
      kernel32Base ? remote_export(process, kernel32Base, "GetLastError") : 0;
   if (loadLibrary == 0 || getLastError == 0) {
      if (listMuted) restore_notifications(process, notificationHead, saved);
      return fail(L"LoadLibraryA");
   }

   const std::string narrow = imagePath.string();
   if (narrow.size() + 1 > 0x1000) return fail(L"image-path-too-long");
   // Every page below is committed inside the client.  Each allocation is
   // guarded as it lands, so a partial failure frees the earlier pages instead
   // of leaking all four; the guards also run before processHandle closes.
   struct PageGuard {
      HANDLE process = nullptr;
      void *page = nullptr;
      ~PageGuard()
      {
         if (page != nullptr && process != nullptr) VirtualFreeEx(process, page, 0, MEM_RELEASE);
      }
   };
   auto *stubPage = static_cast<std::uint8_t *>(VirtualAllocEx(process, nullptr, 0x1000,
      MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
   PageGuard guardStub{process, stubPage};
   auto *pathPage = static_cast<std::uint8_t *>(VirtualAllocEx(process, nullptr, 0x1000,
      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
   PageGuard guardPath{process, pathPage};
   auto *fakePage = static_cast<std::uint8_t *>(VirtualAllocEx(process, nullptr, 0x1000,
      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
   PageGuard guardFake{process, fakePage};
   auto *resultPage = static_cast<std::uint8_t *>(VirtualAllocEx(process, nullptr, 0x1000,
      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
   PageGuard guardResult{process, resultPage};
   if (stubPage == nullptr || pathPage == nullptr || fakePage == nullptr || resultPage == nullptr) {
      if (listMuted) restore_notifications(process, notificationHead, saved);
      return fail(L"allocate");
   }

   // The pool calls the planted function with a context of its own choosing in
   // RCX, so LoadLibraryA cannot be the callback itself -- the first attempt did
   // that and the target died dereferencing a non-path.  The stub loads RCX from
   // its own immediate (the same shape as the manual-map entry stub), reserves
   // shadow space, calls LoadLibraryA, drops the frame and returns.
   std::uint8_t stub[256]{};
   std::size_t stubUsed = 0;
   const auto emit = [&stub, &stubUsed](const void *bytes, std::size_t count) {
      std::memcpy(stub + stubUsed, bytes, count);
      stubUsed += count;
   };
   const std::uint8_t loadRcx[2] = {0x48, 0xB9};
   const std::uint8_t loadRax[2] = {0x48, 0xB8};
   const std::uint64_t pathAddress = reinterpret_cast<std::uint64_t>(pathPage);
   const std::uint64_t callAddress = static_cast<std::uint64_t>(loadLibrary);
   const std::uint8_t callLoadLibrary[] = {0x48, 0x83, 0xEC, 0x28, 0xFF, 0xD0, 0x48, 0x83, 0xC4, 0x28};
   // Park LoadLibraryA's return value and GetLastError where we can read them
   // back.  A zero handle with error 5 is the loader refusing the module; 126
   // or 193 would be a broken dependency or a bad image instead.  Without this
   // the two look identical from outside.
   const std::uint8_t storeRdx[2] = {0x48, 0xBA};
   const std::uint64_t resultAddress = reinterpret_cast<std::uint64_t>(resultPage);
   const std::uint8_t storeRax[] = {0x48, 0x89, 0x02};
   const std::uint64_t gleAddress = static_cast<std::uint64_t>(getLastError);
   const std::uint8_t callGetLastError[] = {0x48, 0x83, 0xEC, 0x28, 0xFF, 0xD1, 0x48, 0x83, 0xC4, 0x28};
   const std::uint64_t errorSlot = resultAddress + 8;
   const std::uint8_t storeError[] = {0x89, 0x01, 0x31, 0xC0, 0xC3};
   // First instruction writes a marker, so a result page that never receives it
   // says the stub did not run at all - as opposed to running and being told no.
   // Without this a zero handle and a dispatch that never fired look identical.
   const std::uint64_t magicSlot = resultAddress + 16;
   const std::uint32_t stubMagic = 0x4D525350U;
   const std::uint8_t storeMagic[] = {0xC7, 0x01};
   emit(loadRcx, sizeof(loadRcx));
   emit(&magicSlot, sizeof(magicSlot));
   emit(storeMagic, sizeof(storeMagic));
   emit(&stubMagic, sizeof(stubMagic));
   emit(loadRcx, sizeof(loadRcx));
   emit(&pathAddress, sizeof(pathAddress));
   emit(loadRax, sizeof(loadRax));
   emit(&callAddress, sizeof(callAddress));
   emit(callLoadLibrary, sizeof(callLoadLibrary));
   emit(storeRdx, sizeof(storeRdx));
   emit(&resultAddress, sizeof(resultAddress));
   emit(storeRax, sizeof(storeRax));
   emit(loadRcx, sizeof(loadRcx));
   emit(&gleAddress, sizeof(gleAddress));
   emit(callGetLastError, sizeof(callGetLastError));
   emit(loadRcx, sizeof(loadRcx));
   emit(&errorSlot, sizeof(errorSlot));
   emit(storeError, sizeof(storeError));

   const bool posted = write_remote(process, reinterpret_cast<std::uint64_t>(pathPage), narrow.c_str(),
         narrow.size() + 1)
      && write_remote(process, reinterpret_cast<std::uint64_t>(stubPage), stub, stubUsed)
      && dispatch_via_thread_pool(process, pid,
         reinterpret_cast<void *>(stubPage),
         reinterpret_cast<std::uint64_t>(fakePage));

   bool loaded = false;
   bool wrongModule = false;
   const std::wstring imageName = imagePath.filename().wstring();
   if (posted) {
      // Wait for *our* file, not for any module that happens to share the base
      // name: the client already has the system dxgi.dll, so a name check would
      // pass before the load even starts and report the wrong path forever.
      std::wstring seen;
      for (int attempt = 0; attempt < 200; ++attempt) {
         const std::wstring appeared = remote_module_path(pid, imageName.c_str());
         if (!appeared.empty()) {
            seen = appeared;
            if (_wcsicmp(appeared.c_str(), imagePath.c_str()) == 0) {
               loaded = true;
               break;
            }
         }
         Sleep(50);
      }
      if (!seen.empty()) std::fprintf(stderr, "LOADER module=%ls\n", seen.c_str());
      if (!loaded && !seen.empty()) wrongModule = true;
   }

   if (kMuteLoaderNotifications
       && !restore_notifications(process, notificationHead, saved))
      std::fprintf(stderr, "LOADER notifications-not-restored\n");
   if (kMuteLoaderNotifications && hookedAt != 0 && !hookBytes.empty()) {
      DWORD previous = 0;
      if (protect_remote(process, hookedAt, hookBytes.size(), PAGE_EXECUTE_READWRITE, &previous)) {
         write_remote(process, hookedAt, hookBytes.data(), hookBytes.size());
         DWORD ignored = 0;
         protect_remote(process, hookedAt, hookBytes.size(), previous, &ignored);
      }
   }

   std::uint64_t remoteHandle = 0;
   std::uint64_t remoteError = 0;
   std::uint32_t remoteMagic = 0;
   read_remote(process, resultAddress, &remoteHandle, sizeof(remoteHandle));
   read_remote(process, resultAddress + 8, &remoteError, sizeof(remoteError));
   read_remote(process, resultAddress + 16, &remoteMagic, sizeof(remoteMagic));
   std::fprintf(stderr, "LOADER ans=0x%llX lasterror=%llu ran=%u module=%llu\n",
      static_cast<unsigned long long>(remoteHandle),
      static_cast<unsigned long long>(remoteError),
      remoteMagic == 0x4D525350U ? 1U : 0U,
      static_cast<unsigned long long>(loaded));

   if (!posted) {
      const char *detail = dispatch_stage();
      std::fprintf(stderr, "LOADER dispatch-stage=%s\n", detail);
      if (stage) {
         std::wstring text(L"dispatch ");
         text.append(detail, detail + std::strlen(detail));
         *stage = text;
      }
      return false;
   }
   if (!loaded) {
      wchar_t text[128]{};
      if (wrongModule) {
         std::swprintf(text, std::size(text), L"wrong-module hmodule=0x%llX err=%llu",
            static_cast<unsigned long long>(remoteHandle),
            static_cast<unsigned long long>(remoteError));
      } else {
         std::swprintf(text, std::size(text), L"module-not-loaded hmodule=0x%llX err=%llu",
            static_cast<unsigned long long>(remoteHandle),
            static_cast<unsigned long long>(remoteError));
      }
      return fail(text);
   }
   // The load left a real module in the client; the depth publisher is started by
   // the same entry the mapper calls, so both deliveries end in the same state.
   manual_map_bringup_stub(pid);
   return true;
}

} // namespace prismshade::windows
