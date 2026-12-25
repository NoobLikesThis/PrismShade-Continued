#include "MSManualMap.h"
#include "MSDetectionGuard.h"
#include "../bridge/MSBridgeLayout.h"
#include "MSSeal.h"
#include "MSOffsetDump.h"
#include "MSTpDispatch.h"
#include "../transport/MSDepthPacket.h"
#include "../platform/MSStringObf.h"
#include "MSNtSyscall.h"

#include <tlhelp32.h>
// K32GetMappedFileNameW, so the fault path can name a module the snapshot's
// table missed without carrying an extra import library.
#include <psapi.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <vector>
#include <map>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <cwchar>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <fstream>
#include <string>
#include "MSApiResolve.h"

// Manual-map PE loader: maps PrismShadeRuntime.dll into the target process
// without calling LoadLibrary.  No new thread is created — an existing target
// thread is hijacked for the duration of the entry call.
//
// Algorithm (ADR 0039, hardened per ADR 0049):
//   1.  Read the PE file and parse its headers.
//   2.  NtCreateSection + NtMapViewOfSection at the DLL's preferred base; fall back to anywhere.
//   3.  Build the virtual-layout image, apply relocations, resolve imports,
//       erase the export directory, seed the security cookie.
//   4.  Write zeroed headers (no MZ/PE signature ever lands) then each section.
//   5.  Apply per-section protections: .text RX, .rdata R, .data RW — no RWX.
//   6.  Randomised completion event; payload and entry stub live in the
//       section slack, never in a private allocation.
//   7.  Suspend a target thread, save CONTEXT, point Rip at the stub, resume.
//   8.  Wait for the event, poll the completion flag, restore the thread.
//   9.  Zero the stub/payload slab; unmap the view on stop.
//
// Every memory, process and thread primitive goes through the direct-syscall
// layer (MSNtSyscall.h) so user-mode hooks on ntdll never see the operation.

namespace prismshade::windows {

static DWORD64 probe_local_present_rva();

// Defined in MSNtSyscall.cpp beside the resolved syscall stubs.
namespace nt { bool create_section_ssn(std::uint32_t *ssn); }

namespace {

constexpr DWORD kStubPage  = 0x1000;
constexpr DWORD kDataPage  = 0x1000;
constexpr DWORD kSlackSize = kStubPage + kDataPage;
// Bridge page: header on the first page, depth payload from BridgePayloadOffset.
// Sized for one 2560x1440 RGBA depth frame with room to spare.
constexpr DWORD kBridgeBytes = 1 * 1024 * 1024;

// Progress block the entry stub writes into the data page.  Completion is
// polled from here instead of being signalled across the process boundary:
// a named event needs OpenEventW(EVENT_MODIFY_STATE) in the target and a
// duplicated handle needs PROCESS_DUP_HANDLE, and a protected target can
// refuse both.  A refused signal used to surface as a full-length wait
// timeout on a mapping that had already finished.
struct RemoteControl {
   volatile DWORD started;   // stub reached the call
   volatile DWORD result;    // entry return value, published by the stub
   volatile DWORD done;      // entry returned and unwound
   volatile DWORD stage;     // stub progress marker, see entryStub
};
constexpr DWORD kControlOffset = 0x400;
static_assert(sizeof(RemoteControl) <= kDataPage - kControlOffset,
   "control block must fit its page");

// How long the stub may take to be scheduled at all, and how long the entry
// itself may run before the injector stops waiting and restores the thread.
constexpr DWORD kStubStartMilliseconds = 5000;
constexpr DWORD kWaitMilliseconds = 30000;

// A pid alone is not a target identity — Windows recycles them.  A cached base
// is only valid while the process creation time still matches.
struct CachedBase {
   std::uintptr_t base = 0;
   std::uint64_t creation = 0;
};

// Remote image base per target, so a later "stop" reuses the mapping the
// "start" created instead of mapping and calling into a second copy.
std::map<DWORD, CachedBase> remoteBases;
// Where each mapped runtime writes its stage word, so the injector can keep
// reading progress after the entry returns.
// Every per-pid address is tagged with the creation time it was resolved for:
// a recycled pid must not hand a later command the old process's memory.
std::map<DWORD, CachedBase> progressWords;
// Bridge page per target, so the injector can read frames after the entry
// returns without keeping a handle open.
struct BridgePage {
   std::uintptr_t base = 0;
   DWORD size = 0;
   std::uint64_t creation = 0;
};
std::map<DWORD, BridgePage> bridgePages;


// Only the live depth bring-up sets this.  Publisher threads created from
// injected code reach ntdll and take a guarded client down.
static bool g_bringUp = false;
static bool g_detectionTriggered = false;


void log(const char *format, ...)
{
   va_list args;
   va_start(args, format);
   std::vprintf(format, args);
   va_end(args);
   std::fflush(stdout);
}

void note_detection(const char *where, std::uint32_t widest, std::uint32_t offenderRva)
{
   g_detectionTriggered = true;
   log("DETECTED %s widest=0x%x floor=0x%llx rva=0x%x\n", where,
      static_cast<unsigned>(widest),
      static_cast<unsigned long long>(detection::kExecutableFloor),
      static_cast<unsigned>(offenderRva));
}

std::vector<std::uint8_t> read_file(const std::filesystem::path &path)
{
   Handle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
   if (!file) return {};
   LARGE_INTEGER size{};
   if (!GetFileSizeEx(file.get(), &size) || size.QuadPart <= 0
      || size.QuadPart > 64 * 1024 * 1024) return {};
   std::vector<std::uint8_t> data(static_cast<std::size_t>(size.QuadPart));
   DWORD read = 0;
   if (!ReadFile(file.get(), data.data(), static_cast<DWORD>(data.size()), &read, nullptr)
      || read != static_cast<DWORD>(data.size())) return {};
   return data;
}

// 0 when the process is gone or unqueryable; callers treat that as a mismatch.
std::uint64_t process_creation_time(DWORD pid)
{
   Handle query(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
   if (!query) return 0;
   FILETIME created{}, exited{}, kernel{}, user{};
   if (!GetProcessTimes(query.get(), &created, &exited, &kernel, &user)) return 0;
   std::uint64_t value = 0;
   std::memcpy(&value, &created, sizeof(value));
   return value;
}

template<class T>
T *rva_ptr(std::uint8_t *base, DWORD rva)
{
   return reinterpret_cast<T *>(base + rva);
}

bool write_remote(HANDLE process, void *destination, const void *source, SIZE_T size)
{
   SIZE_T written = 0;
   const LONG status = nt::NtWriteVirtualMemory(process, destination, source, size, &written);
   if (!nt::succeeded(status) || written != size) {
      std::fprintf(stderr, "DEBUG write addr=%p size=%llu status=0x%08lx written=%llu\n",
         destination, static_cast<unsigned long long>(size),
         static_cast<unsigned long>(status), static_cast<unsigned long long>(written));
      return false;
   }
   return true;
}

bool read_remote(HANDLE process, const void *source, void *destination, SIZE_T size)
{
   SIZE_T read = 0;
   const LONG status = nt::NtReadVirtualMemory(process, const_cast<void *>(source),
      destination, size, &read);
   return nt::succeeded(status) && read == size;
}

// ── private staging and handoff files ────────────────────────────────────────
// The records below are written by this host and read by another process of
// the same user - the client through the runtime, or this injector running
// elevated.  They live in %TEMP%, which every process of that user can write,
// so a deterministic path can be squatted: a squatter keeps its own permissive
// DACL and rewrites the file between the write and the use.  Each file is
// therefore created fresh with a DACL that grants only this user and SYSTEM,
// carries a high mandatory label when the writer can set one, and is refused on
// read unless it is a plain file owned by this user.

bool current_user_sid(std::vector<std::uint8_t> &sid, ULONG infoClass = 1 /* TokenUser */)
{
   using OpenTokenFn = LONG (NTAPI *)(HANDLE, ULONG, PHANDLE);
   using QueryTokenFn = LONG (NTAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);
   const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
   if (ntdll == nullptr) return false;
   const auto openToken =
      reinterpret_cast<OpenTokenFn>(GetProcAddress(ntdll, "NtOpenProcessToken"));
   const auto queryToken =
      reinterpret_cast<QueryTokenFn>(GetProcAddress(ntdll, "NtQueryInformationToken"));
   if (openToken == nullptr || queryToken == nullptr) return false;
   HANDLE token = nullptr;
   if (openToken(GetCurrentProcess(), 0x0008 /* TOKEN_QUERY */, &token) < 0
      || token == nullptr)
      return false;
   ULONG bytes = 0;
   queryToken(token, infoClass, nullptr, 0, &bytes);
   std::vector<std::uint8_t> buffer(bytes);
   const LONG status = queryToken(token, infoClass, buffer.data(), bytes, &bytes);
   CloseHandle(token);
   if (status < 0 || bytes < sizeof(void *)) return false;
   const auto *user = reinterpret_cast<const TOKEN_USER *>(buffer.data());
   if (user->User.Sid == nullptr) return false;
   const auto *raw = reinterpret_cast<const std::uint8_t *>(user->User.Sid);
   // SID: revision, count, 6-byte authority, then count 4-byte sub-authorities.
   const std::size_t length = 8 + 4 * static_cast<std::size_t>(
      reinterpret_cast<const SID *>(user->User.Sid)->SubAuthorityCount);
   if (static_cast<std::size_t>(raw - buffer.data()) + length > bytes) return false;
   sid.assign(raw, raw + length);
   return true;
}

constexpr std::uint8_t kSystemSid[] = {0x01, 0x01, 0, 0, 0, 0, 0, 5, 0x12, 0, 0, 0};

// A DACL holding this user and SYSTEM, full control, nothing else.  Built by
// hand because the injector does not link the security APIs.  CreateFileW wants
// an absolute descriptor (pointer fields), not the self-relative form.
bool private_descriptor(std::vector<std::uint8_t> &descriptor)
{
   std::vector<std::uint8_t> user;
   if (!current_user_sid(user)) return false;
   const std::size_t userAce = sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + user.size();
   const std::size_t systemAce =
      sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + sizeof(kSystemSid);
   const std::size_t aclBytes = sizeof(ACL) + userAce + systemAce;
   descriptor.assign(sizeof(SECURITY_DESCRIPTOR) + aclBytes, 0);
   auto *sd = reinterpret_cast<SECURITY_DESCRIPTOR *>(descriptor.data());
   auto *acl = reinterpret_cast<ACL *>(descriptor.data() + sizeof(SECURITY_DESCRIPTOR));
   sd->Revision = SECURITY_DESCRIPTOR_REVISION;
   sd->Control = SE_DACL_PRESENT;
   sd->Owner = nullptr;
   sd->Group = nullptr;
   sd->Sacl = nullptr;
   sd->Dacl = acl;
   acl->AclRevision = ACL_REVISION;
   acl->AclSize = static_cast<WORD>(aclBytes);
   acl->AceCount = 2;
   std::uint8_t *at = reinterpret_cast<std::uint8_t *>(acl) + sizeof(ACL);
   const auto add = [&at](const std::uint8_t *sid, std::size_t length) {
      auto *ace = reinterpret_cast<ACCESS_ALLOWED_ACE *>(at);
      ace->Header.AceType = ACCESS_ALLOWED_ACE_TYPE;
      ace->Header.AceSize =
         static_cast<WORD>(sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + length);
      ace->Mask = 0x1F01FF;   // FILE_ALL_ACCESS
      std::memcpy(&ace->SidStart, sid, length);
      at += ace->Header.AceSize;
   };
   add(user.data(), user.size());
   add(kSystemSid, sizeof(kSystemSid));
   return true;
}

// High mandatory label: a medium-integrity process of this user can read the
// file but not rewrite it.  Only a writer already at High (the elevated
// injector) can raise a label above its own level, so an unelevated run keeps
// the private DACL alone.
void apply_high_label(HANDLE file)
{
   using SetSecurityFn = LONG (NTAPI *)(HANDLE, ULONG, PSECURITY_DESCRIPTOR);
   const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
   const auto setSecurity = ntdll == nullptr ? nullptr
      : reinterpret_cast<SetSecurityFn>(GetProcAddress(ntdll, "NtSetSecurityObject"));
   if (setSecurity == nullptr) return;
   // S-1-16-12288, the High mandatory level.
   constexpr std::uint8_t kHighSid[] = {0x01, 0x01, 0, 0, 0, 0, 0, 0x10, 0x00, 0x30, 0, 0};
   std::uint8_t buffer[sizeof(SECURITY_DESCRIPTOR_RELATIVE) + sizeof(ACL)
      + sizeof(SYSTEM_MANDATORY_LABEL_ACE) + sizeof(kHighSid)]{};
   auto *sd = reinterpret_cast<SECURITY_DESCRIPTOR_RELATIVE *>(buffer);
   auto *acl = reinterpret_cast<ACL *>(buffer + sizeof(SECURITY_DESCRIPTOR_RELATIVE));
   auto *label = reinterpret_cast<SYSTEM_MANDATORY_LABEL_ACE *>(
      buffer + sizeof(SECURITY_DESCRIPTOR_RELATIVE) + sizeof(ACL));
   label->Header.AceType = SYSTEM_MANDATORY_LABEL_ACE_TYPE;
   label->Header.AceSize = static_cast<WORD>(
      sizeof(SYSTEM_MANDATORY_LABEL_ACE) - sizeof(DWORD) + sizeof(kHighSid));
   label->Mask = 0x1;   // SYSTEM_MANDATORY_LABEL_NO_WRITE_UP
   std::memcpy(&label->SidStart, kHighSid, sizeof(kHighSid));
   acl->AclRevision = ACL_REVISION;
   acl->AclSize = static_cast<WORD>(sizeof(ACL) + label->Header.AceSize);
   acl->AceCount = 1;
   sd->Revision = SECURITY_DESCRIPTOR_REVISION;
   sd->Control = SE_SELF_RELATIVE | SE_SACL_PRESENT;
   // NtSetSecurityObject takes a self-relative descriptor: header offsets are
   // 32-bit DWORDs starting after the 20-byte relative header.
   sd->Sacl = static_cast<DWORD>(sizeof(SECURITY_DESCRIPTOR_RELATIVE));
   setSecurity(file, 0x10 /* LABEL_SECURITY_INFORMATION */, sd);
}

// Creates `path` fresh with the private DACL.  An existing record - stale from
// an earlier run, or planted - is removed first; a file that cannot be removed
// is one that cannot be made private, so the write is refused.
Handle create_private_file(const std::filesystem::path &path)
{
   std::vector<std::uint8_t> descriptor;
   if (!private_descriptor(descriptor)) return Handle{};
   SECURITY_ATTRIBUTES attributes{};
   attributes.nLength = sizeof(attributes);
   attributes.lpSecurityDescriptor = descriptor.data();
   for (int attempt = 0; attempt < 8; ++attempt) {
      const HANDLE file = CreateFileW(path.c_str(),
         GENERIC_READ | GENERIC_WRITE | 0x00080000 /* WRITE_OWNER, for the label */,
         FILE_SHARE_READ, &attributes, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (file != INVALID_HANDLE_VALUE) {
         apply_high_label(file);
         return Handle(file);
      }
      const DWORD error = GetLastError();
      if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) return Handle{};
      if (!DeleteFileW(path.c_str())) return Handle{};
   }
   return Handle{};
}

// Refuses a record that is not a plain file owned by this user: a reparse
// point (the path redirected elsewhere) or another account's file is not ours.
bool validate_private_file(HANDLE file)
{
   FILE_ATTRIBUTE_TAG_INFO tag{};
   if (!GetFileInformationByHandleEx(file, FileAttributeTagInfo, &tag, sizeof(tag))
      || (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
      return false;

   using QuerySecurityFn = LONG (NTAPI *)(HANDLE, ULONG, PSECURITY_DESCRIPTOR, ULONG, PULONG);
   const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
   const auto querySecurity = ntdll == nullptr ? nullptr
      : reinterpret_cast<QuerySecurityFn>(GetProcAddress(ntdll, "NtQuerySecurityObject"));
   if (querySecurity == nullptr) return false;
   std::uint8_t buffer[0x200]{};
   ULONG needed = 0;
   if (querySecurity(file, 0x1 /* OWNER_SECURITY_INFORMATION */,
          reinterpret_cast<PSECURITY_DESCRIPTOR>(buffer), sizeof(buffer), &needed) < 0
      || needed > sizeof(buffer))
      return false;
   const auto *sd = reinterpret_cast<const SECURITY_DESCRIPTOR_RELATIVE *>(buffer);
   if ((sd->Control & SE_SELF_RELATIVE) == 0 || sd->Owner == 0) return false;
   const auto ownerOffset = static_cast<std::size_t>(sd->Owner);
   if (ownerOffset < sizeof(SECURITY_DESCRIPTOR_RELATIVE) || ownerOffset > needed
      || needed - ownerOffset < 8)
      return false;
   const auto *owner = reinterpret_cast<const SID *>(buffer + ownerOffset);
   const std::size_t ownerBytes = 8 + 4 * static_cast<std::size_t>(owner->SubAuthorityCount);
   if (needed - ownerOffset < ownerBytes) return false;
   std::vector<std::uint8_t> self;
   std::vector<std::uint8_t> tokenOwner;
   if (!current_user_sid(self)) return false;
   if (self.size() == ownerBytes && std::memcmp(self.data(), owner, ownerBytes) == 0)
      return true;
   // An elevated process's files are owned by BUILTIN\Administrators (its token
   // owner), not by the user SID in the token.  The two SIDs differ in length, so
   // compare only after the user check falls through, not as an early refusal.
   if (!current_user_sid(tokenOwner, 4 /* TokenOwner */)) return false;
   return tokenOwner.size() == ownerBytes
      && std::memcmp(tokenOwner.data(), owner, ownerBytes) == 0;
}

Handle open_private_file(const std::filesystem::path &path, DWORD access)
{
   Handle file(CreateFileW(path.c_str(), access | READ_CONTROL,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
      FILE_FLAG_OPEN_REPARSE_POINT | FILE_ATTRIBUTE_NORMAL, nullptr));
   if (!file || !validate_private_file(file.get())) return Handle{};
   return file;
}

bool write_private_file(const std::filesystem::path &path, const void *data, std::size_t size)
{
   Handle file = create_private_file(path);
   if (!file) return false;
   DWORD wrote = 0;
   return WriteFile(file.get(), data, static_cast<DWORD>(size), &wrote, nullptr)
      && wrote == size;
}

bool read_private_file(const std::filesystem::path &path, std::string &text)
{
   Handle file = open_private_file(path, GENERIC_READ);
   if (!file) return false;
   char buffer[192]{};
   DWORD got = 0;
   if (!ReadFile(file.get(), buffer, sizeof(buffer) - 1, &got, nullptr) || got == 0)
      return false;
   text.assign(buffer, got);
   return true;
}

std::filesystem::path handoff_path(const wchar_t *name, DWORD pid)
{
   wchar_t folder[MAX_PATH]{};
   if (GetTempPathW(MAX_PATH, folder) == 0) return {};
   wchar_t file[MAX_PATH]{};
   _snwprintf_s(file, MAX_PATH, _TRUNCATE, L"%lsprismshade-%ls-%lu.txt", folder, name,
      static_cast<unsigned long>(pid));
   return std::filesystem::path(file);
}

// The record carries the process creation time it was written for, so a reader
// can tell a live handoff from one left behind for a recycled pid.
bool write_bridge_handoff(DWORD pid, std::uintptr_t base, DWORD size, std::uint64_t chain)
{
   const std::filesystem::path path = handoff_path(L"bridge", pid);
   if (path.empty()) return false;
   char text[96]{};
   const int length = _snprintf_s(text, sizeof(text), _TRUNCATE, "%llx %lx %llx %llx\n",
      static_cast<unsigned long long>(base), static_cast<unsigned long>(size),
      static_cast<unsigned long long>(chain),
      static_cast<unsigned long long>(process_creation_time(pid)));
   return length > 0 && write_private_file(path, text, static_cast<std::size_t>(length));
}

bool write_maparg_handoff(DWORD pid, std::uintptr_t argument)
{
   const std::filesystem::path path = handoff_path(L"maparg", pid);
   if (path.empty()) return false;
   char text[64]{};
   const int length = _snprintf_s(text, sizeof(text), _TRUNCATE, "%llx %llx\n",
      static_cast<unsigned long long>(argument),
      static_cast<unsigned long long>(process_creation_time(pid)));
   return length > 0 && write_private_file(path, text, static_cast<std::size_t>(length));
}

// Parses a bridge handoff and checks it against the live target: it must belong
// to this process instance, and the address must be a committed region of it
// large enough for the recorded size - a number in a file is not a pointer.
bool read_bridge_handoff(DWORD pid, std::uintptr_t *base, DWORD *size, std::uint64_t *chain)
{
   const std::filesystem::path path = handoff_path(L"bridge", pid);
   if (path.empty()) return false;
   std::string text;
   if (!read_private_file(path, text)) return false;
   char *end = nullptr;
   const unsigned long long parsedBase = std::strtoull(text.c_str(), &end, 16);
   if (end == nullptr || *end == 0 || parsedBase == 0) return false;
   const unsigned long parsedSize = std::strtoul(end, &end, 16);
   const unsigned long long parsedChain = std::strtoull(end, &end, 16);
   const unsigned long long parsedCreation = std::strtoull(end, &end, 16);
   if (parsedSize == 0) return false;
   if (parsedCreation == 0 || parsedCreation != process_creation_time(pid)) {
      log("MANUALMAP handoff-stale pid=%lu\n", static_cast<unsigned long>(pid));
      return false;
   }
   Handle process(OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid));
   MEMORY_BASIC_INFORMATION info{};
   if (!process
      || VirtualQueryEx(process.get(),
            reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(parsedBase)), &info,
            sizeof(info)) != sizeof(info)
      || info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0
      || info.RegionSize < parsedSize) {
      log("MANUALMAP handoff-not-in-target base=0x%llx size=0x%lx\n", parsedBase, parsedSize);
      return false;
   }
   if (base != nullptr) *base = static_cast<std::uintptr_t>(parsedBase);
   if (size != nullptr) *size = static_cast<DWORD>(parsedSize);
   if (chain != nullptr) *chain = static_cast<std::uint64_t>(parsedChain);
   return true;
}

// Suspend, write, resume.  Borrowed from the reference kit: it resolves
// NtSuspendProcess/NtResumeProcess at init and brackets every write with them.  A
// vptr the client can rewrite between two of our polls is a race we cannot win by
// polling faster; it is a race that stops existing while the client is not running.
// Failures are not fatal - a client that refuses to be suspended still gets the
// write, it just keeps the old race - so every call is best-effort and logged once.
using NtProcessFn = LONG(NTAPI *)(HANDLE);

struct ProcessSuspension {
   HANDLE process = nullptr;
   NtProcessFn resume = nullptr;
   bool suspended = false;

   explicit ProcessSuspension(HANDLE target) : process(target)
   {
      static NtProcessFn suspend = [] () -> NtProcessFn {
         HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
         return ntdll == nullptr ? nullptr
            : reinterpret_cast<NtProcessFn>(GetProcAddress(ntdll, "NtSuspendProcess"));
      }();
      resume = [] () -> NtProcessFn {
         HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
         return ntdll == nullptr ? nullptr
            : reinterpret_cast<NtProcessFn>(GetProcAddress(ntdll, "NtResumeProcess"));
      }();
      if (process != nullptr && suspend != nullptr && resume != nullptr) {
         suspended = suspend(process) == 0;
      }
   }

   ~ProcessSuspension()
   {
      if (suspended && resume != nullptr) resume(process);
   }
};

namespace {

DWORD gRearmPid = 0;
std::uint64_t gRearmCreation = 0;
void *gRearmEntry = nullptr;
unsigned char gRearmPatch[12]{};
unsigned char gRearmOriginal[12]{};
bool gRearmReady = false;
DWORD64 gClearSlot = 0;

}

bool protect_remote(HANDLE process, void *address, SIZE_T size, DWORD protection,
   DWORD *previous = nullptr);

// The runtime no longer copies its trampoline image into the page: a memcpy from
// injected code into that page is the one step that ended every live OM run, and
// a client parked immediately before it (stage 117) survives three seconds.
// It publishes the finished image instead, and this performs the write, the
// promote and the entry flip from outside the process - the same operations this
// host already applies to the Present page, where the client never notices.
bool install_cave_thunk(HANDLE process, DWORD pid, DWORD64 detour, DWORD64 *thunk,
   DWORD64 *cave, DWORD64 nearTarget = 0);

// QPC of the most recent entry flip, so the first OM call can be placed either
// side of it instead of guessed from a stage word.
static long long gLastFlipQpc = 0;

static bool complete_om_relay(HANDLE process, DWORD64 bridge, std::uint64_t trampolineBase,
   std::uint64_t *doneSequence, std::size_t recordAt = BridgeRelayOffset,
   std::size_t stepsAt = BridgeRelayStepsOffset, std::size_t ackAt = BridgeRelayAckOffset)
{
   if (process == nullptr || bridge == 0 || doneSequence == nullptr) return false;
   BridgeRelayImage record{};
   const bool recordRead = read_remote(process,
      reinterpret_cast<const void *>(bridge + recordAt), &record, sizeof(record));
   // A handoff that is never completed is invisible from the log otherwise: the
   // runtime has already parked its stage word and nothing else would print.
   // Three lines are enough to tell a stale record from a wrong address.
   static int relayProbes = 0;
   if (relayProbes < 3) {
      ++relayProbes;
      log("MANUALMAP om relay probe read=%u bridge=%llx seq=%llu bytes=%lu steps=%lu tramp=%llx want=%llx\n",
         recordRead ? 1U : 0U, static_cast<unsigned long long>(bridge),
         static_cast<unsigned long long>(record.sequence),
         static_cast<unsigned long>(record.bytes),
         static_cast<unsigned long>(record.steps),
         static_cast<unsigned long long>(record.trampoline),
         static_cast<unsigned long long>(trampolineBase));
   }
   if (!recordRead) return false;
   // Odd while the runtime is writing, unchanged once it has been completed.
   if (record.sequence == 0 || (record.sequence & 1U) != 0) return false;
   if (record.sequence == *doneSequence) return false;
   *doneSequence = record.sequence;
   if (record.bytes == 0 || record.bytes > 30 || record.steps == 0
       || record.steps > BridgeRelaySteps) {
      log("MANUALMAP om relay: refusing bytes=%lu steps=%lu\n",
         static_cast<unsigned long>(record.bytes),
         static_cast<unsigned long>(record.steps));
      return false;
   }
   // The record has to name the page this host allocated and the entry the
   // runtime actually resolved; anything else is a stale record from a previous
   // map in the same process and must not be written.
   // Anywhere inside the page this host committed, not only its first slot: the
   // Present hook claims a trampoline slot before the OM route runs, so an exact
   // match against the page base refused every live handoff while the bench -
   // which installs a single detour - matched.
   const std::uint64_t trampolineEnd = trampolineBase + 0x8000ULL;
   if (record.trampoline < trampolineBase || record.trampoline >= trampolineEnd
       || (record.trampoline & 63U) != 0 || record.entry == 0 || record.detour == 0) {
      log("MANUALMAP om relay: refusing record tramp=%llx want=%llx entry=%llx detour=%llx\n",
         static_cast<unsigned long long>(record.trampoline),
         static_cast<unsigned long long>(trampolineBase),
         static_cast<unsigned long long>(record.entry),
         static_cast<unsigned long long>(record.detour));
      return false;
   }
   BridgeRelayStep steps[BridgeRelaySteps]{};
   if (!read_remote(process, reinterpret_cast<const void *>(bridge + stepsAt),
          steps, record.steps * sizeof(BridgeRelayStep))) {
      log("MANUALMAP om relay: step read failed steps=%lu\n",
         static_cast<unsigned long>(record.steps));
      return false;
   }
   // The client only reported what it decoded.  The prologue bytes are read here,
   // the RIP-relative operands are rebased here against the address the code will
   // actually live at, and the image is written here - no page of the client's is
   // written by injected code and nothing is relocated inside the process.
   unsigned char image[64]{};
   if (!read_remote(process,
          reinterpret_cast<const void *>(static_cast<std::uintptr_t>(record.entry)),
          image, record.bytes)) {
      log("MANUALMAP om relay: prologue read failed bytes=%lu\n",
         static_cast<unsigned long>(record.bytes));
      return false;
   }
   const std::intptr_t entryAddress = static_cast<std::intptr_t>(record.entry);
   const std::intptr_t tramp = static_cast<std::intptr_t>(record.trampoline);
   for (std::uint32_t index = 0; index < record.steps; ++index) {
      const BridgeRelayStep &step = steps[index];
      if (step.ripRelative == 0) continue;
      const std::size_t span = step.offset + step.length;
      if (step.length == 0 || span > record.bytes
          || span < static_cast<std::size_t>(step.immediateBytes) + 4) {
         log("MANUALMAP om relay: step out of range offset=%lu length=%lu\n",
            static_cast<unsigned long>(step.offset),
            static_cast<unsigned long>(step.length));
         return false;
      }
      const std::size_t at = span - step.immediateBytes - 4;
      std::int32_t displacement = 0;
      std::memcpy(&displacement, image + at, 4);
      const std::intptr_t oldNext = entryAddress + static_cast<std::intptr_t>(span);
      const std::intptr_t newNext = tramp + static_cast<std::intptr_t>(span);
      const std::intptr_t rebased = (oldNext + displacement) - newNext;
      if (rebased < INT32_MIN || rebased > INT32_MAX) {
         log("MANUALMAP om relay: displacement out of range offset=%lu\n",
            static_cast<unsigned long>(step.offset));
         return false;
      }
      const std::int32_t value = static_cast<std::int32_t>(rebased);
      std::memcpy(image + at, &value, 4);
   }
   // mov rax, entry + stolen; jmp rax - the way back into the displaced prologue.
   unsigned char back[12] = {0x48, 0xB8};
   const std::uint64_t resume = record.entry + record.bytes;
   std::memcpy(back + 2, &resume, sizeof(resume));
   back[10] = 0xFF;
   back[11] = 0xE0;
   if (record.bytes + sizeof(back) > sizeof(image)) {
      log("MANUALMAP om relay: image overflow bytes=%lu\n",
         static_cast<unsigned long>(record.bytes));
      return false;
   }
   std::memcpy(image + record.bytes, back, sizeof(back));
   const std::size_t imageBytes = record.bytes + sizeof(back);
   auto *trampoline = reinterpret_cast<void *>(static_cast<std::uintptr_t>(record.trampoline));
   // The page is shared by every patch in a group and the first one left it
   // execute-read, so it is re-opened for each write rather than once per run.
   DWORD previous = 0;
   if (!protect_remote(process, trampoline, imageBytes, PAGE_EXECUTE_READWRITE, &previous)) {
      log("MANUALMAP om relay: trampoline protect failed\n");
      return false;
   }
   if (!write_remote(process, trampoline, image, imageBytes)) {
      log("MANUALMAP om relay: trampoline write failed\n");
      // Never leave the page executable and writable behind.
      protect_remote(process, trampoline, imageBytes, previous);
      return false;
   }
   if (!protect_remote(process, trampoline, imageBytes, PAGE_EXECUTE_READ, &previous)) {
      log("MANUALMAP om relay: promote failed\n");
      return false;
   }
   auto *entry = reinterpret_cast<void *>(static_cast<std::uintptr_t>(record.entry));
   unsigned char original[12]{};
   const bool haveOriginal = read_remote(process, entry, original, sizeof(original));
   // CFG: a jump into the mapper's private page is an indirect transfer to an
   // address the loader never registered.  A thunk inside a loaded module's own
   // code section is a target CFG accepts, so that is the shipped default.
   std::uint64_t target = record.detour;
   // Forward-only cell: the entry keeps its jump, and the jump lands on the
   // trampoline that holds the displaced prologue instead of on the hook body.
   // Bytes patched, no stub code run - the one variable that separates "the
   // client ends on the patch" from "the client ends inside the hook".
   if (GetEnvironmentVariableW(L"PRISMSHADE_SELF_JUMP", nullptr, 0) != 0) {
      target = record.trampoline;
      log("MANUALMAP om relay: self-jump target=0x%llx (prologue only)\n",
         static_cast<unsigned long long>(target));
   } else if (GetEnvironmentVariableW(L"PRISMSHADE_PRIVATE_TRAMPOLINE", nullptr, 0) == 0) {
      // Shipped default: a target inside a loaded module's code section, not the
      // mapper's private page.  PRISMSHADE_PRIVATE_TRAMPOLINE=1 restores the old
      // target for A/B.
      DWORD64 thunk = 0;
      DWORD64 cave = 0;
      if (install_cave_thunk(process, GetProcessId(process), record.detour, &thunk, &cave,
             record.entry)) {
         target = thunk;
         log("MANUALMAP om relay: cave thunk=0x%llx cave=0x%llx\n",
            static_cast<unsigned long long>(thunk),
            static_cast<unsigned long long>(cave));
      } else {
         log("MANUALMAP om relay: cave missing, private trampoline target kept\n");
      }
   }
   // The patch can never be longer than the prologue the trampoline replays.
   // That image ends with `mov rax, entry + bytes; jmp rax`, so a twelve-byte
   // absolute jump written over an eleven-byte steal hands the client back the
   // second byte of the jump itself (FF E0's tail) and leaves its instruction
   // stream mid-decode: measured, the first OM call after the flip enters at
   // stage 104, never returns, and ends the client with 0xC0000409.  A five-byte
   // rel32 jump fits the shortest steal the runtime accepts, so it is preferred;
   // the absolute form is kept only for a steal that displaced all twelve bytes.
   unsigned char patch[12] = {0x48, 0xB8};
   std::size_t patchBytes = sizeof(patch);
   std::memcpy(patch + 2, &target, sizeof(target));
   patch[10] = 0xFF;
   patch[11] = 0xE0;
   if (record.bytes < sizeof(patch)) {
      const std::intptr_t relFrom = static_cast<std::intptr_t>(record.entry) + 5;
      const std::intptr_t relTo = static_cast<std::intptr_t>(target) - relFrom;
      if (record.bytes < 5 || relTo < INT32_MIN || relTo > INT32_MAX) {
         log("MANUALMAP om relay: refusing patch bytes=%lu target=%llx rel=%lld\n",
            static_cast<unsigned long>(record.bytes),
            static_cast<unsigned long long>(target),
            static_cast<long long>(relTo));
         return false;
      }
      patch[0] = 0xE9;
      const std::int32_t displacement = static_cast<std::int32_t>(relTo);
      std::memcpy(patch + 1, &displacement, sizeof(displacement));
      patchBytes = 5;
   }
   // Bytes 5..11 keep the client's own prologue: a five-byte patch does not
   // displace them, and the window re-arm writes all twelve, so re-applying the
   // patch has to leave them untouched instead of zeroing the tail.
   if (patchBytes < sizeof(patch)) {
      if (!haveOriginal) {
         log("MANUALMAP om relay: entry read failed\n");
         return false;
      }
      std::memcpy(patch + patchBytes, original + patchBytes, sizeof(patch) - patchBytes);
   }
   if (!protect_remote(process, entry, sizeof(patch), PAGE_EXECUTE_READWRITE, &previous)) {
      log("MANUALMAP om relay: entry protect failed\n");
      return false;
   }
   // A prologue is several instructions long, so a thread entering between two
   // of the writes below could decode a hybrid of old and new bytes.  Freeze the
   // client for the patch, and put the original bytes back if any write fails:
   // a half-written prologue is worse than no patch at all.
   bool head = false;
   {
      ProcessSuspension freeze(process);
      if (!freeze.suspended) log("MANUALMAP om relay: patch-unsuspended\n");
      // Everything after the first byte lands first and the opcode lands last, so
      // even a thread that runs during the window sees the original prologue or a
      // complete jump - never a displaced prologue followed by a stray tail.
      const bool tail = write_remote(process, static_cast<unsigned char *>(entry) + 1,
         patch + 1, patchBytes - 1);
      LARGE_INTEGER flipQpc{};
      QueryPerformanceCounter(&flipQpc);
      gLastFlipQpc = static_cast<long long>(flipQpc.QuadPart);
      // The reader is a different process and never sees gLastFlipQpc: publish the
      // flip stamp into the bridge so the first-call delta can be computed live.
      if (bridge != 0) {
         const std::uint64_t flipStamp = static_cast<std::uint64_t>(flipQpc.QuadPart);
         write_remote(process, reinterpret_cast<void *>(static_cast<std::uintptr_t>(bridge) + 0x740),
            &flipStamp, sizeof(flipStamp));
      }
      head = tail && write_remote(process, entry, patch, 1);
      if (!head && haveOriginal) {
         const bool rolledBack = write_remote(process, entry, original, sizeof(original));
         log("MANUALMAP om relay: patch rolled back=%u\n", rolledBack ? 1U : 0U);
      }
   }
   {
      // The replay is the only code the client runs that nobody has looked at.
      // Read all three sites back from the client: the trampoline page that
      // replays the displaced prologue, the target the entry now jumps to, and
      // the entry itself after the flip.  A stolen instruction that cut a
      // displacement, or a jump-back that lands mid-instruction, shows here.
      const auto hex = [](const unsigned char *bytes, std::size_t count, char *out) {
         for (std::size_t i = 0; i < count; ++i) {
            std::snprintf(out + i * 3, 4, "%02x ", bytes[i]);
         }
      };
      char line[3 * 32 + 1]{};
      unsigned char readback[32]{};
      const std::size_t trampBytes = imageBytes < sizeof(readback)
         ? imageBytes : sizeof(readback);
      if (read_remote(process, trampoline, readback, trampBytes)) {
         hex(readback, trampBytes, line);
         log("MANUALMAP om relay: trampoline-readback %s\n", line);
      } else {
         log("MANUALMAP om relay: trampoline-readback failed\n");
      }
      if (read_remote(process, reinterpret_cast<void *>(static_cast<std::uintptr_t>(target)),
             readback, sizeof(patch))) {
         hex(readback, sizeof(patch), line);
         log("MANUALMAP om relay: target-readback %s\n", line);
      } else {
         log("MANUALMAP om relay: target-readback failed\n");
      }
      if (read_remote(process, entry, readback, patchBytes)) {
         hex(readback, patchBytes, line);
         log("MANUALMAP om relay: entry-readback %s\n", line);
      } else {
         log("MANUALMAP om relay: entry-readback failed\n");
      }
   }
   protect_remote(process, entry, sizeof(patch), previous);
   if (!head) {
      log("MANUALMAP om relay: entry write failed\n");
      return false;
   }
   // Kept so the host can open another window without re-mapping anything.
   if (gClearSlot != 0 && record.entry != gClearSlot) {
      // present relay: not the entry the re-arm writes
   } else {
   gRearmPid = GetProcessId(process);
   gRearmCreation = process_creation_time(gRearmPid);
   gRearmEntry = entry;
   std::memcpy(gRearmPatch, patch, sizeof(patch));
   std::memcpy(gRearmOriginal, original, sizeof(original));
   gRearmReady = true;
   }
   const std::uint64_t ack = record.sequence;
   write_remote(process, reinterpret_cast<void *>(bridge + ackAt), &ack, sizeof(ack));
   {
      wchar_t restoreText[16]{};
      const DWORD holdMs = GetEnvironmentVariableW(L"PRISMSHADE_RESTORE_MS",
         restoreText, 16) > 0 ? static_cast<DWORD>(_wtoi(restoreText)) : 0;
      wchar_t idleText[16]{};
      const DWORD idleMs = GetEnvironmentVariableW(L"PRISMSHADE_CYCLE_IDLE_MS",
         idleText, 16) > 0 ? static_cast<DWORD>(_wtoi(idleText)) : 0;
      wchar_t cycleText[16]{};
      const DWORD cycles = GetEnvironmentVariableW(L"PRISMSHADE_CYCLES",
         cycleText, 16) > 0 ? static_cast<DWORD>(_wtoi(cycleText)) : 1;
      if (holdMs > 0 && haveOriginal) {
         // The first window is closed here.  The cycle loop below only re-arms for
         // extra cycles, so with cycles=1 it never ran and the entry stayed patched
         // for the whole session: measured, client gone about nine seconds in with
         // the writes still landing.
         Sleep(holdMs);
         DWORD windowOff = 0;
         if (protect_remote(process, entry, sizeof(original), PAGE_EXECUTE_READWRITE,
               &windowOff)) {
            const bool windowOffWritten = write_remote(process, entry, original,
               sizeof(original));
            protect_remote(process, entry, sizeof(original), windowOff);
            log("MANUALMAP relay: window restored yes=%u\n",
               windowOffWritten ? 1U : 0U);
         }
         // The page is clean for most of the session: a brief window every
         // cycle is enough for a burst of depth frames, and a long-lived patch
         // is what the client ends the session over.
         for (DWORD cycle = 1; cycle < cycles; ++cycle) {
            log("MANUALMAP relay: cycle %lu idle %lu ms\n",
               static_cast<unsigned long>(cycle),
               static_cast<unsigned long>(idleMs));
            Sleep(idleMs);
            DWORD again = 0;
            if (!protect_remote(process, entry, sizeof(patch),
                  PAGE_EXECUTE_READWRITE, &again)) break;
            bool headOn = false;
            {
               // Same freeze and rollback as the first patch: a cycle that
               // fails halfway must not leave a hybrid prologue behind.
               ProcessSuspension freeze(process);
               const bool tailOn = write_remote(process,
                  static_cast<unsigned char *>(entry) + 2, patch + 2, 10);
               headOn = tailOn && write_remote(process, entry, patch, 2);
               if (!headOn && haveOriginal)
                  write_remote(process, entry, original, sizeof(original));
            }
            protect_remote(process, entry, sizeof(patch), again);
            log("MANUALMAP relay: cycle %lu patch again yes=%u\n",
               static_cast<unsigned long>(cycle), headOn ? 1U : 0U);
            Sleep(holdMs);
            DWORD off = 0;
            if (!protect_remote(process, entry, sizeof(original),
                  PAGE_EXECUTE_READWRITE, &off)) break;
            bool putOff = false;
            {
               ProcessSuspension freeze(process);
               putOff = write_remote(process, entry, original, sizeof(original));
            }
            protect_remote(process, entry, sizeof(original), off);
            log("MANUALMAP relay: cycle %lu restored yes=%u\n",
               static_cast<unsigned long>(cycle), putOff ? 1U : 0U);
         }
      }
   }
   log("MANUALMAP om relay: trampoline image=%lu stolen=%lu steps=%lu patch=%lu promoted entry-flip=1 detour=%llx tramp=%llx\n",
      static_cast<unsigned long>(imageBytes),
      static_cast<unsigned long>(record.bytes),
      static_cast<unsigned long>(record.steps),
      static_cast<unsigned long>(patchBytes),
      static_cast<unsigned long long>(record.detour),
      static_cast<unsigned long long>(record.trampoline));
   return true;
}

bool protect_remote(HANDLE process, void *address, SIZE_T size, DWORD protection,
                    DWORD *previous)
{
   void *base = address;
   SIZE_T region = size;
   ULONG old = 0;
   const LONG status = nt::NtProtectVirtualMemory(process, &base, &region, protection, &old);
   if (previous) *previous = old;
   if (!nt::succeeded(status)) {
      std::fprintf(stderr, "DEBUG protect addr=%p size=%llu prot=0x%lx status=0x%08lx\n",
         address, static_cast<unsigned long long>(size), static_cast<unsigned long>(protection),
         static_cast<unsigned long>(status));
      return false;
   }
   return true;
}

// ── imports ──────────────────────────────────────────────────────────────────
// Writes resolved function addresses into the IAT.  Returns false on the first
// unresolved symbol.
bool resolve_imports(std::uint8_t *image, std::size_t imageSize, const IMAGE_NT_HEADERS64 &nt)
{
   const auto &impDir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
   if (impDir.VirtualAddress == 0 || impDir.Size == 0) return true;
   if (impDir.VirtualAddress >= imageSize
      || sizeof(IMAGE_IMPORT_DESCRIPTOR) > imageSize - impDir.VirtualAddress) {
      std::fprintf(stderr, "MANUALMAP import-directory-out-of-range rva=0x%lx size=0x%lx\n",
         static_cast<unsigned long>(impDir.VirtualAddress),
         static_cast<unsigned long>(impDir.Size));
      return false;
   }

   auto *desc = rva_ptr<IMAGE_IMPORT_DESCRIPTOR>(image, impDir.VirtualAddress);
   // Every walk below is bounded by the image rather than by a terminator
   // inside it: a table with no null descriptor - or one that points back at
   // itself - runs out of room and is refused instead of read forever.
   for (;; ++desc) {
      const auto descAt = static_cast<std::size_t>(
         reinterpret_cast<const std::uint8_t *>(desc) - image);
      if (descAt > imageSize || sizeof(*desc) > imageSize - descAt) return false;
      if (desc->Name == 0) break;
      if (desc->Name >= imageSize) return false;
      const char *dllName = rva_ptr<char>(image, desc->Name);
      if (std::memchr(dllName, '\0', imageSize - desc->Name) == nullptr) {
         std::fprintf(stderr, "MANUALMAP import-name-unterminated\n");
         return false;
      }
      HMODULE mod = LoadLibraryA(dllName);
      if (!mod) {
         std::fprintf(stderr, "MANUALMAP import-load-failed dll=%s\n", dllName);
         return false;
      }

      // OriginalFirstThunk → names; FirstThunk → IAT slots we write.
      const DWORD namesRva = desc->OriginalFirstThunk
         ? desc->OriginalFirstThunk : desc->FirstThunk;
      if (namesRva >= imageSize || desc->FirstThunk >= imageSize) return false;
      auto *origThunk = rva_ptr<IMAGE_THUNK_DATA64>(image, namesRva);
      auto *iatThunk  = rva_ptr<IMAGE_THUNK_DATA64>(image, desc->FirstThunk);

      for (;; ++origThunk, ++iatThunk) {
         const auto thunkAt = static_cast<std::size_t>(
            reinterpret_cast<const std::uint8_t *>(origThunk) - image);
         const auto iatAt = static_cast<std::size_t>(
            reinterpret_cast<const std::uint8_t *>(iatThunk) - image);
         if (thunkAt > imageSize || sizeof(*origThunk) > imageSize - thunkAt
            || iatAt > imageSize || sizeof(*iatThunk) > imageSize - iatAt)
            return false;
         if (origThunk->u1.AddressOfData == 0) break;
         FARPROC fn = nullptr;
         if (IMAGE_SNAP_BY_ORDINAL64(origThunk->u1.Ordinal)) {
            fn = GetProcAddress(mod, MAKEINTRESOURCEA(IMAGE_ORDINAL64(origThunk->u1.Ordinal)));
         } else {
            const DWORD ibnRva = static_cast<DWORD>(origThunk->u1.AddressOfData);
            if (ibnRva >= imageSize
               || offsetof(IMAGE_IMPORT_BY_NAME, Name) >= imageSize - ibnRva)
               return false;
            const auto *ibn = rva_ptr<IMAGE_IMPORT_BY_NAME>(image, ibnRva);
            const std::size_t hintRoom =
               imageSize - ibnRva - offsetof(IMAGE_IMPORT_BY_NAME, Name);
            if (std::memchr(ibn->Name, '\0', hintRoom) == nullptr) return false;
            fn = GetProcAddress(mod, ibn->Name);
         }
         if (!fn) {
            std::fprintf(stderr, "MANUALMAP import-resolve-failed dll=%s\n", dllName);
            return false;
         }
         iatThunk->u1.Function = reinterpret_cast<ULONGLONG>(fn);
      }
   }
   return true;
}

// ── base relocations ─────────────────────────────────────────────────────────
void apply_relocs(std::uint8_t *image, std::size_t imageSize, const IMAGE_NT_HEADERS64 &nt,
                  std::ptrdiff_t delta)
{
   if (delta == 0) return;
   const auto &relDir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
   if (relDir.VirtualAddress == 0 || relDir.Size == 0) return;
   // A directory that points outside the image is a corrupt file, not a
   // relocation list: refuse rather than walk past the buffer.
   if (relDir.VirtualAddress >= imageSize
      || relDir.Size > imageSize - relDir.VirtualAddress) return;

   auto *block = rva_ptr<IMAGE_BASE_RELOCATION>(image, relDir.VirtualAddress);
   const auto *end  = reinterpret_cast<std::uint8_t *>(block) + relDir.Size;

   while (reinterpret_cast<std::uint8_t *>(block) < end && block->SizeOfBlock >= sizeof(*block)) {
      const auto remaining = static_cast<std::size_t>(end - reinterpret_cast<std::uint8_t *>(block));
      if (block->SizeOfBlock > remaining) break;

      const auto count = (block->SizeOfBlock - sizeof(*block)) / sizeof(WORD);
      const auto *entries = reinterpret_cast<const WORD *>(block + 1);

      for (std::size_t i = 0; i < count; ++i) {
         const int type   = entries[i] >> 12;
         const int offset = entries[i] & 0x0fff;
         if (type == IMAGE_REL_BASED_DIR64) {
            const std::size_t at = static_cast<std::size_t>(block->VirtualAddress) + offset;
            if (at >= imageSize || sizeof(std::uint64_t) > imageSize - at) continue;
            auto *slot = rva_ptr<std::uint64_t>(image, static_cast<DWORD>(at));
            *slot = static_cast<std::uint64_t>(static_cast<std::int64_t>(*slot) + delta);
         }
      }

      block = reinterpret_cast<IMAGE_BASE_RELOCATION *>(
         reinterpret_cast<std::uint8_t *>(block) + block->SizeOfBlock);
   }
}

// The NT headers and the section table, bounded by the file.  Every route that
// reads a PE out of a file goes through this first: e_lfanew is file-controlled,
// and a section table past the buffer is an out-of-bounds read waiting to
// happen.
bool headers_in_file(const std::vector<std::uint8_t> &image, const IMAGE_NT_HEADERS64 *&nt)
{
   nt = nullptr;
   if (image.size() < sizeof(IMAGE_DOS_HEADER)) return false;
   const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(image.data());
   if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
   const std::size_t ntOffset = static_cast<std::size_t>(dos->e_lfanew);
   if (ntOffset < sizeof(IMAGE_DOS_HEADER) || ntOffset > image.size()
      || sizeof(IMAGE_NT_HEADERS64) > image.size() - ntOffset)
      return false;
   const auto *candidate = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(image.data() + ntOffset);
   if (candidate->Signature != IMAGE_NT_SIGNATURE
      || candidate->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64
      || candidate->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
      return false;
   const std::size_t sectionTable = ntOffset + sizeof(IMAGE_NT_HEADERS64);
   if (static_cast<std::size_t>(candidate->FileHeader.NumberOfSections)
         > (image.size() - sectionTable) / sizeof(IMAGE_SECTION_HEADER))
      return false;
   if (candidate->OptionalHeader.SizeOfImage == 0) return false;
   nt = candidate;
   return true;
}

// ── export lookup / erasure ──────────────────────────────────────────────────
// The injector never LoadLibrary's the runtime; the entry RVA comes from the
// image it is about to map. The export directory is then erased before the
// image lands, so the export names are not a memory signature.
bool find_export_rva(const std::uint8_t *image, std::size_t size,
                     const IMAGE_NT_HEADERS64 &nt, const char *wanted, DWORD &rvaOut)
{
   const auto &dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
   if (dir.VirtualAddress == 0) return false;
   if (dir.VirtualAddress > size
      || sizeof(IMAGE_EXPORT_DIRECTORY) > size - dir.VirtualAddress) return false;
   const auto *exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY *>(image + dir.VirtualAddress);

   const std::size_t nameCount = static_cast<std::size_t>(exports->NumberOfNames);
   const std::size_t functionCount = static_cast<std::size_t>(exports->NumberOfFunctions);
   if (nameCount > 65536 || functionCount > 65536) return false;

   const std::size_t namesOffset = static_cast<std::size_t>(exports->AddressOfNames);
   const std::size_t ordinalsOffset = static_cast<std::size_t>(exports->AddressOfNameOrdinals);
   const std::size_t functionsOffset = static_cast<std::size_t>(exports->AddressOfFunctions);
   if (namesOffset > size || nameCount * sizeof(DWORD) > size - namesOffset) return false;
   if (ordinalsOffset > size || nameCount * sizeof(WORD) > size - ordinalsOffset) return false;
   if (functionsOffset > size || functionCount * sizeof(DWORD) > size - functionsOffset) return false;

   for (std::size_t i = 0; i < nameCount; ++i) {
      DWORD nameRva = 0;
      std::memcpy(&nameRva, image + namesOffset + i * sizeof(DWORD), sizeof(DWORD));
      if (nameRva >= size) continue;
      const char *name = reinterpret_cast<const char *>(image + nameRva);
      // Never read past the end of the buffer looking for a terminator: a
      // truncated name is simply not the export we want.
      const std::size_t nameLimit = std::min<std::size_t>(128, size - nameRva);
      bool matches = true;
      std::size_t c = 0;
      for (; c < nameLimit; ++c) {
         if (name[c] == '\0' || wanted[c] == '\0') {
            matches = name[c] == wanted[c];
            break;
         }
         if (name[c] != wanted[c]) {
            matches = false;
            break;
         }
      }
      if (c == nameLimit) matches = false;
      if (!matches) continue;

      WORD ordinal = 0;
      std::memcpy(&ordinal, image + ordinalsOffset + i * sizeof(WORD), sizeof(WORD));
      if (static_cast<std::size_t>(ordinal) >= functionCount) continue;
      std::memcpy(&rvaOut, image + functionsOffset + static_cast<std::size_t>(ordinal) * sizeof(DWORD),
         sizeof(DWORD));
      return true;
   }
   return false;
}

void erase_export_directory(std::vector<std::uint8_t> &image, IMAGE_NT_HEADERS64 &nt)
{
   auto &dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
   if (dir.VirtualAddress == 0) return;

   const std::size_t size = image.size();
   if (dir.VirtualAddress > size
      || sizeof(IMAGE_EXPORT_DIRECTORY) > size - dir.VirtualAddress) {
      dir.VirtualAddress = 0;
      dir.Size = 0;
      return;
   }

   auto *exports = rva_ptr<IMAGE_EXPORT_DIRECTORY>(image.data(), dir.VirtualAddress);
   const DWORD moduleName = exports->Name;
   const DWORD names = exports->AddressOfNames;
   const DWORD namesCount = exports->NumberOfNames;

   auto zero_string = [&image](DWORD rva) {
      if (rva == 0 || rva >= image.size()) return;
      char *text = reinterpret_cast<char *>(image.data() + rva);
      const std::size_t limit = image.size() - rva;
      for (std::size_t i = 0; i < limit && text[i] != '\0'; ++i) text[i] = '\0';
   };

   zero_string(moduleName);
   if (names != 0 && names < size && namesCount < 65536
      && static_cast<std::size_t>(namesCount) * sizeof(DWORD) <= size - names) {
      for (DWORD i = 0; i < namesCount; ++i) {
         DWORD nameRva = 0;
         std::memcpy(&nameRva, image.data() + names + static_cast<std::size_t>(i) * sizeof(DWORD),
            sizeof(DWORD));
         zero_string(nameRva);
      }
   }

   std::memset(exports, 0, sizeof(*exports));
   dir.VirtualAddress = 0;
   dir.Size = 0;
}

// ── metadata scrub ──────────────────────────────────────────────────────────
// Once the imports are resolved and the relocations applied the only metadata
// left is the kind a scanner reads by hand: the debug directory's PDB path, the
// import descriptors' DLL names, and the relocation blocks.  None of it is used
// again, and each one names either this project or the build machine.
void scrub_image_metadata(std::vector<std::uint8_t> &image, IMAGE_NT_HEADERS64 &nt)
{
   auto &dirs = nt.OptionalHeader.DataDirectory;
   const auto zero_range = [&image](DWORD rva, DWORD size) {
      if (rva == 0 || size == 0 || rva >= image.size()) return false;
      if (size > image.size() - rva) size = static_cast<DWORD>(image.size() - rva);
      std::memset(image.data() + rva, 0, size);
      return true;
   };

   // CodeView record: the absolute PDB path of the build machine.
   if (zero_range(dirs[IMAGE_DIRECTORY_ENTRY_DEBUG].VirtualAddress,
          dirs[IMAGE_DIRECTORY_ENTRY_DEBUG].Size)) {
      dirs[IMAGE_DIRECTORY_ENTRY_DEBUG].VirtualAddress = 0;
      dirs[IMAGE_DIRECTORY_ENTRY_DEBUG].Size = 0;
   }

   // Import descriptors: each names a DLL in ASCII; every thunk is already bound.
   const DWORD importRva = dirs[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
   if (importRva != 0 && importRva < image.size()
      && sizeof(IMAGE_IMPORT_DESCRIPTOR) <= image.size() - importRva) {
      auto *desc = rva_ptr<IMAGE_IMPORT_DESCRIPTOR>(image.data(), importRva);
      for (int i = 0; i < 512 && desc->Name != 0; ++i, ++desc) {
         if (desc->Name >= image.size()) break;
         char *name = reinterpret_cast<char *>(image.data() + desc->Name);
         const std::size_t room = image.size() - desc->Name;
         std::size_t length = 0;
         while (length < room && length < 0x100 && name[length] != '\0') ++length;
         if (length != 0 && length < room) std::memset(name, 0, length);
      }
   }

   // Relocation blocks: consumed by apply_relocs, dead weight after it.
   if (zero_range(dirs[IMAGE_DIRECTORY_ENTRY_BASERELOC].VirtualAddress,
          dirs[IMAGE_DIRECTORY_ENTRY_BASERELOC].Size)) {
      dirs[IMAGE_DIRECTORY_ENTRY_BASERELOC].VirtualAddress = 0;
      dirs[IMAGE_DIRECTORY_ENTRY_BASERELOC].Size = 0;
   }
}

// The loader registers a CFG bitmap for an image; a manual map has none, so a
// call through any guard-checked pointer would be a CFG violation.  Clearing the
// flags in the image before it lands keeps the entry callable.
void clear_control_flow_guard(std::vector<std::uint8_t> &image, IMAGE_NT_HEADERS64 &nt)
{
   const auto &dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG];
   if (dir.VirtualAddress == 0 || dir.VirtualAddress >= image.size()) return;
   if (dir.Size < offsetof(IMAGE_LOAD_CONFIG_DIRECTORY64, GuardFlags) + 4) return;
   if (sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64) > image.size() - dir.VirtualAddress) return;
   auto *cfg = rva_ptr<IMAGE_LOAD_CONFIG_DIRECTORY64>(image.data(), dir.VirtualAddress);
   if (cfg->Size < offsetof(IMAGE_LOAD_CONFIG_DIRECTORY64, GuardFlags) + 4) return;
   cfg->GuardFlags = 0;
   cfg->GuardCFFunctionTable = 0;
   cfg->GuardCFFunctionCount = 0;
}

// ── security cookie ──────────────────────────────────────────────────────────
void seed_security_cookie(std::vector<std::uint8_t> &image, const IMAGE_NT_HEADERS64 &nt,
                          std::uintptr_t remoteBase, std::uintptr_t preferred)
{
   const auto &loadCfg = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG];
   if (loadCfg.VirtualAddress == 0
      || loadCfg.Size < offsetof(IMAGE_LOAD_CONFIG_DIRECTORY64, SecurityCookie) + 8) return;
   if (loadCfg.VirtualAddress > image.size()
      || sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64) > image.size() - loadCfg.VirtualAddress) return;

   auto *cfg = rva_ptr<IMAGE_LOAD_CONFIG_DIRECTORY64>(image.data(), loadCfg.VirtualAddress);
   const ULONGLONG address = cfg->SecurityCookie;
   if (address == 0 || address < preferred) return;
   const ULONGLONG offset = address - static_cast<ULONGLONG>(preferred);
   if (offset > image.size() || sizeof(ULONGLONG) > image.size() - static_cast<std::size_t>(offset)) return;

   ULONGLONG cookie = GetTickCount64() ^ static_cast<ULONGLONG>(remoteBase);
   cookie &= ~ULONGLONG(3);   // keep low two bits clear — MSVC convention
   if (cookie < 0x100) cookie += 0x100;
   std::memcpy(image.data() + offset, &cookie, sizeof(cookie));
}

// ── section protections ──────────────────────────────────────────────────────
// NtMapViewOfSection maps the whole view with one protection.  After the final
// flush apply per-section values derived from IMAGE_SCN_MEM_* characteristics so
// the resident image looks like a normal load: .text is PAGE_EXECUTE_READ,
// .rdata is PAGE_READONLY, .data is PAGE_READWRITE — nothing stays RWX.
DWORD section_prot(DWORD characteristics)
{
   const bool executable = (characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
   const bool writable   = (characteristics & IMAGE_SCN_MEM_WRITE)   != 0;
   const bool readable   = (characteristics & IMAGE_SCN_MEM_READ)    != 0;
   if (executable && writable) return PAGE_EXECUTE_READWRITE;
   if (executable)             return PAGE_EXECUTE_READ;
   if (writable)               return PAGE_READWRITE;
   if (readable)               return PAGE_READONLY;
   return PAGE_NOACCESS;
}

// Flips a page of the target's own image to PAGE_EXECUTE_READWRITE from outside
// the process.  A guarded client ends the thread on the first protection call
// made from injected code (measured: stage 48, exit 0xc0000005, no byte landed),
// so the injected image only ever reads protection and the change happens here.
// The window is region-clamped: a fixed window ran off the end of dxgi's image
// and failed with ERROR_INVALID_ADDRESS (487), leaving the patch site read-only.
void make_code_writable(HANDLE process, DWORD64 address, const char *what)
{
   if (address == 0) return;
   const DWORD64 targetBase = address & ~static_cast<DWORD64>(0xFFF);
   DWORD64 protectBase = targetBase;
   DWORD64 protectSize = 0x1000;
   MEMORY_BASIC_INFORMATION region{};
   if (VirtualQueryEx(process, reinterpret_cast<LPCVOID>(targetBase), &region,
          sizeof(region)) == sizeof(region)) {
      const DWORD64 regionBase = reinterpret_cast<DWORD64>(region.BaseAddress);
      const DWORD64 regionEnd = regionBase + region.RegionSize;
      protectBase = targetBase > regionBase + 0x40000 ? targetBase - 0x40000 : regionBase;
      protectSize = regionEnd > protectBase ? regionEnd - protectBase : 0x1000;
      if (protectSize > 0xC0000) protectSize = 0xC0000;
   }
   DWORD oldProtect = 0;
   if (VirtualProtectEx(process,
          reinterpret_cast<void *>(static_cast<std::uintptr_t>(protectBase)),
          static_cast<SIZE_T>(protectSize), PAGE_EXECUTE_READWRITE, &oldProtect))
      log("MANUALMAP %s writable old=0x%lx\n", what, static_cast<unsigned long>(oldProtect));
   else
      log("MANUALMAP %s protect-failed error=%lu\n", what, GetLastError());
}

// A code cave: a run of padding inside an executable section of a module the
// client already has loaded.  The entry the chain calls has to read as a normal
// image page at query time - MEM_IMAGE, executable - and a private page does not,
// which is what every one of our kills had in common.
bool find_code_cave(HANDLE process, DWORD pid, DWORD64 *address, DWORD64 *moduleBase,
   DWORD64 nearTarget)
{
   HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
   if (snapshot == INVALID_HANDLE_VALUE) return false;
   MODULEENTRY32 module{};
   module.dwSize = sizeof(module);
   bool found = false;
   DWORD64 caveAddress = 0;
   DWORD64 caveModule = 0;
   DWORD64 bestDistance = ~static_cast<DWORD64>(0);
   // The cave is the jump target of a 5-byte E9, so it has to sit inside rel32 of
   // the entry: a cave 2 GB away is a cave that cannot be reached.  Rather than
   // take the first run the snapshot offers, keep the nearest one that qualifies.
   const auto reachable = [nearTarget](DWORD64 candidate) {
      if (nearTarget == 0) return true;
      const long long delta = static_cast<long long>(candidate)
         - static_cast<long long>(nearTarget);
      return delta > -0x7FFF0000LL && delta < 0x7FFF0000LL;
   };
   if (Module32First(snapshot, &module) != FALSE) {
      do {
         const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(module.modBaseAddr);
         const DWORD64 moduleBytes = static_cast<DWORD64>(module.modBaseSize);
         const DWORD64 span = moduleBytes > 0x800000 ? 0x800000 : moduleBytes;
         if (base == 0 || span < 1024) continue;
         std::vector<std::uint8_t> image(static_cast<std::size_t>(span));
         SIZE_T got = 0;
         if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base), image.data(),
                image.size(), &got) || got < 1024)
            continue;
         std::size_t run = 0;
         for (std::size_t i = 0; i < static_cast<std::size_t>(got); ++i) {
            const std::uint8_t byte = image[i];
            if (byte == 0x90 || byte == 0xCC) {
               ++run;
            } else {
               run = 0;
               continue;
            }
            if (run < 48) continue;
            const DWORD64 candidate = static_cast<DWORD64>(base) + i + 1 - run;
            if (!reachable(candidate)) { run = 0; continue; }
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQueryEx(process, reinterpret_cast<LPCVOID>(candidate), &info, sizeof(info))
                == sizeof(info)
                && info.Type == MEM_IMAGE
                && (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) != 0) {
               const DWORD64 distance = nearTarget == 0 ? 0
                  : static_cast<DWORD64>(candidate > nearTarget ? candidate - nearTarget
                        : nearTarget - candidate);
               if (distance < bestDistance) {
                  found = true;
                  bestDistance = distance;
                  caveAddress = candidate;
                  caveModule = static_cast<DWORD64>(base);
               }
               break;
            }
         }
      } while (Module32Next(snapshot, &module) != FALSE);
   }
   CloseHandle(snapshot);
   if (!found) return false;
   *address = caveAddress;
   if (moduleBase != nullptr) *moduleBase = caveModule;
   return true;
}

// Writes `mov rax, detour; jmp rax` into a cave, then puts the page's protection
// back and flushes, so the entry the chain calls lives in image code and reads as
// image code.
bool install_cave_thunk(HANDLE process, DWORD pid, DWORD64 detour, DWORD64 *thunk, DWORD64 *cave,
   DWORD64 nearTarget)
{
   DWORD64 found = 0;
   DWORD64 moduleBase = 0;
   if (!find_code_cave(process, pid, &found, &moduleBase, nearTarget)) return false;
   std::uint8_t code[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};
   std::memcpy(code + 2, &detour, sizeof(detour));
   DWORD oldProtect = 0;
   if (!VirtualProtectEx(process, reinterpret_cast<void *>(static_cast<std::uintptr_t>(found)),
          sizeof(code), PAGE_EXECUTE_READWRITE, &oldProtect))
      return false;
   const bool written = WriteProcessMemory(process,
      reinterpret_cast<void *>(static_cast<std::uintptr_t>(found)), code, sizeof(code), nullptr) != FALSE;
   DWORD restored = 0;
   VirtualProtectEx(process, reinterpret_cast<void *>(static_cast<std::uintptr_t>(found)),
      sizeof(code), oldProtect, &restored);
   FlushInstructionCache(process, reinterpret_cast<void *>(static_cast<std::uintptr_t>(found)),
      sizeof(code));
   if (!written) return false;
   if (thunk != nullptr) *thunk = found;
   if (cave != nullptr) *cave = moduleBase;
   return true;
}

// ── capture slot, installed from outside ─────────────────────────────────────
// The runtime publishes the immediate context it resolved, the entry that takes a
// bound depth view from OMSetRenderTargets, and a ready flag.  Every write that
// changes the client happens here: the clone, the patched slot, the object's
// vptr.  The context came from the client's own GetDevice/GetImmediateContext, so
// there is no guessing about which object it is, but the slot is still checked to
// be image code before the flip - a table that is not a device context is refused
// rather than redirected.
// A flag file beside this executable, because the depth host is spawned by the
// launcher and a launcher that builds its own environment never forwards a
// variable the operator set in the shell.  A file cannot be dropped that way.
static bool env_flag(const wchar_t *name)
{
   wchar_t text[8]{};
   const DWORD got = GetEnvironmentVariableW(name, text, 8);
   return got > 0 && text[0] != L'0' && text[0] != L'\0';
}

static bool flag_file_present(const wchar_t *name)
{
   wchar_t path[MAX_PATH]{};
   const DWORD got = GetModuleFileNameW(nullptr, path, MAX_PATH);
   if (got == 0 || got >= MAX_PATH) return false;
   std::size_t length = 0;
   while (length + 1 < static_cast<std::size_t>(MAX_PATH) && path[length] != L'\0') ++length;
   // Cut back to the directory the executable sits in.
   while (length > 0 && path[length - 1] != L'\\') --length;
   if (length == 0) return false;
   for (std::size_t i = 0; name[i] != L'\0' && length + 1 < static_cast<std::size_t>(MAX_PATH); ++i)
      path[length++] = name[i];
   path[length] = L'\0';
   return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

// Suspend, write, resume.  Borrowed from the reference kit: it resolves
// NtSuspendProcess/NtResumeProcess at init and brackets every write with them.  A
// vptr the client can rewrite between two of our polls is a race we cannot win by
// polling faster; it is a race that stops existing while the client is not running.
// Failures are not fatal - a client that refuses to be suspended still gets the
// write, it just keeps the old race - so every call is best-effort and logged once.
namespace {

// Pinning the page the vptr points at is the belt to the suspension's braces: a
// locked page cannot be trimmed out and refilled from the client's own file image
// while we are between writes.
void lock_remote_page(HANDLE process, const void *address)
{
   using NtLockFn = LONG(NTAPI *)(PVOID *, PSIZE_T, ULONG, PULONG);
   static NtLockFn lock = [] () -> NtLockFn {
      HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
      return ntdll == nullptr ? nullptr
         : reinterpret_cast<NtLockFn>(GetProcAddress(ntdll, "NtLockVirtualMemory"));
   }();
   if (lock == nullptr || process == nullptr || address == nullptr) return;
   PVOID base = const_cast<void *>(address);
   SIZE_T size = 0x1000;
   ULONG old = 0;
   // The handle has to be the target process, and NtLockVirtualMemory works on the
   // caller's own address space only - so this is a no-op across processes unless
   // the page happens to be ours.  Kept as evidence rather than as protection.
   (void)lock(&base, &size, 0, &old);
}
}

bool install_context_capture(HANDLE process, DWORD pid, DWORD64 bridgeBase)
{
   if (process == nullptr || bridgeBase == 0) return false;
   // Offsets come from MSDepthPacket.h; the host links the transport anyway, and
   // these two are the only ones that never change shape.
   constexpr std::size_t kCaptureOffset = 0x330;
   constexpr std::size_t kOMSetSlot = 33;
   constexpr std::size_t kCloneEntries = 160;

   DWORD64 context = 0;
   DWORD64 hook = 0;
   DWORD64 hookUav = 0;
   DWORD64 hookShader = 0;
   DWORD64 hookClear = 0;
   // Ten seconds, not three: the request is published from the client's own
   // Present, and a client that is unfocused or still loading can take several
   // seconds to reach its next frame.
   for (int tick = 0; tick < 100; ++tick) {
      DWORD64 request[6]{};
      if (ReadProcessMemory(process,
             reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(bridgeBase) + kCaptureOffset),
             request, sizeof(request), nullptr)
          && request[0] != 0 && request[1] != 0 && request[2] == 1) {
         context = request[0];
         hook = request[1];
         hookUav = request[3];
         hookShader = request[4];
         hookClear = request[5];
         break;
      }
      Sleep(100);
   }
   if (context == 0 || hook == 0) {
      log("MANUALMAP capture no-request\n");
      return false;
   }
   // A switch the stub can see: this image cannot read the host's folder, so the
   // word travels in the bridge page.  With it set the slot is still installed
   // and not sampled, which separates "the copy kills" from "the install kills".
   {
      DWORD64 sampleOff = flag_file_present(L"prismshade-no-sample.flag") ? 1 : 0;
      // 0x3D0, not 0x350.  The capture request occupies 0x330..0x35F and its
      // slot 4 (the PSSetShader entry) sits on 0x350, so the no-sample switch read
      // a live function pointer as "do not sample": om33=32132, held=2674,
      // samples=0 — the same class of collision as the bare-hook word.
      WriteProcessMemory(process,
         reinterpret_cast<void *>(static_cast<std::uintptr_t>(bridgeBase) + 0x3D0),
         &sampleOff, sizeof(sampleOff), nullptr);
      if (sampleOff != 0) log("MANUALMAP no-sample armed\n");
      // Bare hook: the entry is called and does nothing beyond the client's own
      // call, so a run with the flip on and this set isolates the flip itself.
      DWORD64 hookBare = flag_file_present(L"prismshade-hook-bare.flag") ? 1 : 0;
      // 0x3E8, not 0x358.  The capture request starts at 0x330 and its slot 5
      // (the ClearDepthStencilView entry) lands on 0x358, so the bare-hook switch
      // shared a word with a live function pointer.  The stub read the pointer as
      // "bare hook on" and returned from every OM call before sampling: om33=20850,
      // held=1040, samples=0, stage 103, for the whole 06:44 session.
      WriteProcessMemory(process,
         reinterpret_cast<void *>(static_cast<std::uintptr_t>(bridgeBase) + 0x3E8),
         &hookBare, sizeof(hookBare), nullptr);
      if (hookBare != 0) log("MANUALMAP hook-bare armed\n");
      // Inline entry patch: the stub patches the real OMSetRenderTargets entry and
      // keeps its displaced bytes in the mapper's trampoline page, so no vtable
      // of the client's is touched at all.
      DWORD64 inlineOm = flag_file_present(L"prismshade-inline-om.flag") ? 1 : 0;
      WriteProcessMemory(process,
         reinterpret_cast<void *>(static_cast<std::uintptr_t>(bridgeBase)
            + ::psbridge::kBisectInlineOm),
         &inlineOm, sizeof(inlineOm), nullptr);
      if (inlineOm != 0) log("MANUALMAP inline-om armed\n");
   }

   void *table = nullptr;
   if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(context)),
          &table, sizeof(table), nullptr) || table == nullptr) {
      log("MANUALMAP capture context-read-failed error=%lu\n", GetLastError());
      return false;
   }
   DWORD64 original[kCloneEntries]{};
   if (!ReadProcessMemory(process, table, original, sizeof(original), nullptr)
       || original[kOMSetSlot] == 0) {
      log("MANUALMAP capture table-read-failed error=%lu\n", GetLastError());
      return false;
   }
   MEMORY_BASIC_INFORMATION info{};
   if (VirtualQueryEx(process,
          reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(original[kOMSetSlot])),
          &info, sizeof(info)) != sizeof(info)
       || info.Type != MEM_IMAGE) {
      log("MANUALMAP capture slot-not-image type=%lu\n",
         static_cast<unsigned long>(info.Type));
      return false;
   }

   // Probe-only: the request was read, the context and its slot were validated,
   // and nothing is written anywhere.  The no-flip run still took the client
   // down, so the next question is whether any of this host's writes does it or
   // whether the stub's own attach is enough on its own.
   if (flag_file_present(L"prismshade-no-thunks.flag")) {
      log("MANUALMAP capture probe-only context=0x%llx slot=0x%llx no-writes\n",
         static_cast<unsigned long long>(context),
         static_cast<unsigned long long>(original[kOMSetSlot]));
      return true;
   }
   // Entry-patch route: the stub patches the client's own OMSetRenderTargets
   // entry and keeps the displaced bytes in the trampoline page delivered below.
   // Nothing of the client's table is cloned and no vptr is written - that flip
   // is the single write every dead session has in common, and the 06:32 run
   // proved a flipped context whose slots are still never called (om33=0 for 40
   // seconds while Present counted 257): the client dispatches its draw slots
   // from a cached pointer, so the clone buys nothing and the flip costs a
   // destabiised window.  The stub asks for this route by writing the flag file
   // the launcher drops in the kit folder.
   if (flag_file_present(L"prismshade-om-patch.flag")) {
      log("MANUALMAP capture entry-patch route: no clone, no vptr flip slot=0x%llx\n",
         static_cast<unsigned long long>(original[kOMSetSlot]));
      return true;
   }
   DWORD64 thunk = 0;
   DWORD64 cave = 0;
   // No code-cave write at all: the clone slot points straight at the stub's own
   // entry, which lives in the manually mapped image - private memory, not a
   // signed module's section.  This is the default now: a cave thunk is a byte
   // range written inside a loaded module's .text, and that is the last thing
   // this route still did to an image a client can hash.  Caves stay available
   // behind the flag for comparing the two.
   // Measured, not preferred: the direct-entry build produced zero detour
   // entries and no depth at all on a live client, while the cave build published
   // frames 415..625 at 1920x1080 from the same slots.  A call through a vtable
   // into the manually mapped image evidently does not survive this client, so
   // the cave is the default again and direct entry stays behind its flag.
   const bool directEntry = flag_file_present(L"prismshade-direct-thunk.flag");
   if (directEntry) {
      thunk = hook;
      log("MANUALMAP capture direct-entry slot=0x%llx no-cave\n",
         static_cast<unsigned long long>(hook));
   } else if (!install_cave_thunk(process, pid, hook, &thunk, &cave)) {
      log("MANUALMAP capture cave-missing\n");
      return false;
   }
   // The UAV variant gets its own cave: two thunks, two sites, same clone.
   DWORD64 thunkUav = 0;
   DWORD64 caveUav = 0;
   if (hookUav != 0) {
      if (directEntry) thunkUav = hookUav;
      else install_cave_thunk(process, pid, hookUav, &thunkUav, &caveUav);
   }
   // PSSetShader (slot 9): the detour point the reference external uses.  It fires
   // mid-frame, where a depth view really is bound - this client passes nullptr to
   // OMSetRenderTargets almost every call, so the OM slots alone publish nothing.
   constexpr std::size_t kSetShaderSlot = 9;
   DWORD64 thunk9 = 0;
   if (hookShader != 0) {
      if (directEntry) thunk9 = hookShader;
      else install_cave_thunk(process, pid, hookShader, &thunk9, nullptr);
   }
   log("MANUALMAP capture slot9 hook=0x%llx thunk=0x%llx\n",
      static_cast<unsigned long long>(hookShader),
      static_cast<unsigned long long>(thunk9));
   // Slot 53: the clear detour.  On the entry route this fires once a frame and
   // is handed the depth view directly, so it is the view source that does not
   // depend on the OM slots ever seeing a non-null target.
   constexpr std::size_t kClearSlot = 53;
   DWORD64 thunkClear = 0;
   if (hookClear != 0) {
      if (directEntry) thunkClear = hookClear;
      else install_cave_thunk(process, pid, hookClear, &thunkClear, nullptr);
   }
   log("MANUALMAP capture slot53 hook=0x%llx thunk=0x%llx\n",
      static_cast<unsigned long long>(hookClear),
      static_cast<unsigned long long>(thunkClear));
   // Same shape as the swapchain clone: the qword under the vptr (RTTI/COL) is
   // preserved, the copy sits one qword in, and one slot is exchanged.
   DWORD64 column = 0;
   ReadProcessMemory(process,
      reinterpret_cast<LPCVOID>(reinterpret_cast<std::uintptr_t>(table) - 8),
      &column, sizeof(column), nullptr);
   auto *clone = static_cast<DWORD64 *>(VirtualAllocEx(process, nullptr,
      sizeof(DWORD64) * (1 + kCloneEntries), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
   if (clone == nullptr) {
      log("MANUALMAP capture alloc-failed error=%lu\n", GetLastError());
      return false;
   }
   std::vector<DWORD64> staged(1 + kCloneEntries, 0);
   staged[0] = column;
   std::memcpy(staged.data() + 1, original, sizeof(original));
   staged[1 + kOMSetSlot] = thunk;
   if (thunkUav != 0) staged[1 + 34] = thunkUav;
   if (thunk9 != 0) staged[1 + kSetShaderSlot] = thunk9;
   if (thunkClear != 0) staged[1 + kClearSlot] = thunkClear;
   if (!WriteProcessMemory(process, clone, staged.data(),
          staged.size() * sizeof(DWORD64), nullptr)) {
      log("MANUALMAP capture clone-write-failed error=%lu\n", GetLastError());
      VirtualFreeEx(process, clone, 0, MEM_RELEASE);
      return false;
   }
   void *redirected = reinterpret_cast<void *>(clone + 1);
   // Bisect, one run: the clone and both thunks are built, and the context's own
   // vptr is left alone.  If the client survives this, the death is that single
   // pointer write and not anything the thunks do; if it dies anyway, the flip
   // is innocent and the capture has to come off the context vtable entirely.
   wchar_t noFlipText[8]{};
   const bool noFlip = (GetEnvironmentVariableW(L"PRISMSHADE_NO_FLIP", noFlipText, 8) > 0
      && noFlipText[0] == L'1') || flag_file_present(L"prismshade-no-flip.flag");
   if (noFlip) {
      log("MANUALMAP capture clone-only context=0x%llx clone=0x%llx thunk=0x%llx thunk34=0x%llx no-flip\n",
         static_cast<unsigned long long>(context),
         static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(clone)),
         static_cast<unsigned long long>(thunk),
         static_cast<unsigned long long>(thunkUav));
      return true;
   }
   {
      // The flip itself is the single write this client has ended sessions over.
      // Freeze it, write, thaw: while it is suspended the client cannot restore its
      // table, cannot dispatch through the old one, and cannot observe the change
      // mid-instruction.
      ProcessSuspension freeze(process);
      if (!freeze.suspended) log("MANUALMAP capture flip-unsuspended\n");
      if (!WriteProcessMemory(process,
             reinterpret_cast<void *>(static_cast<std::uintptr_t>(context)),
             &redirected, sizeof(redirected), nullptr)) {
         log("MANUALMAP capture flip-failed error=%lu\n", GetLastError());
         VirtualFreeEx(process, clone, 0, MEM_RELEASE);
         return false;
      }
      lock_remote_page(process, reinterpret_cast<void *>(static_cast<std::uintptr_t>(context)));
   }
   // Publish where the flip went so the reader can prove, every other second,
   // that the client has not put its own table back.  A clone that installs and
   // is never called and a clone the client quietly reverts look identical from
   // a counter that stays at zero.
   {
      const DWORD64 expect = static_cast<DWORD64>(reinterpret_cast<std::uintptr_t>(redirected));
      WriteProcessMemory(process,
         reinterpret_cast<void *>(static_cast<std::uintptr_t>(bridgeBase) + 0x3B0),
         &expect, sizeof(expect), nullptr);
      DWORD64 observed = 0;
      ReadProcessMemory(process, reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(context)),
         &observed, sizeof(observed), nullptr);
      log("MANUALMAP capture flip-verify vptr=0x%llx expected=0x%llx match=%d\n",
         static_cast<unsigned long long>(observed),
         static_cast<unsigned long long>(expect), observed == expect ? 1 : 0);
   }
   log("MANUALMAP capture live context=0x%llx table=0x%llx clone=0x%llx thunk=0x%llx thunk34=0x%llx module=0x%llx\n",
      static_cast<unsigned long long>(context),
      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(table)),
      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(clone)),
      static_cast<unsigned long long>(thunk),
      static_cast<unsigned long long>(thunkUav),
      static_cast<unsigned long long>(cave));
   return true;
}

bool apply_section_protections(HANDLE process, std::uint8_t *base, const IMAGE_NT_HEADERS64 &nt)
{
   const std::uint64_t imageSize = nt.OptionalHeader.SizeOfImage;
   if (imageSize == 0 || (imageSize & 0xFFF) != 0) return false;
   const auto *section = IMAGE_FIRST_SECTION(&nt);

   bool ok = true;
   for (WORD i = 0; i < nt.FileHeader.NumberOfSections; ++i, ++section) {
      const DWORD vsize = section->Misc.VirtualSize ? section->Misc.VirtualSize : section->SizeOfRawData;
      if (!vsize) continue;
      // A section outside the view is a forged header: protecting it would
      // change pages this host never allocated, and skipping it would leave
      // the image half protected.
      if (section->VirtualAddress >= imageSize
         || vsize > imageSize - section->VirtualAddress) {
         log("MANUALMAP section-protect-refused index=%u va=0x%lx size=0x%lx image=0x%llx\n",
            static_cast<unsigned>(i), static_cast<unsigned long>(section->VirtualAddress),
            static_cast<unsigned long>(vsize),
            static_cast<unsigned long long>(imageSize));
         return false;
      }
      DWORD pages = (vsize + 0xFFFU) & ~0xFFFU;
      const DWORD room = static_cast<DWORD>(imageSize - section->VirtualAddress);
      if (pages > room) pages = room;
      if (!protect_remote(process, base + section->VirtualAddress, pages,
             section_prot(section->Characteristics)))
         ok = false;
   }
   // PE headers → read-only (erased earlier but protect the page anyway)
   if (nt.OptionalHeader.SizeOfHeaders == 0
      || nt.OptionalHeader.SizeOfHeaders > imageSize)
      return false;
   const DWORD headerPages = (nt.OptionalHeader.SizeOfHeaders + 0xFFFU) & ~0xFFFU;
   if (!protect_remote(process, base, headerPages, PAGE_READONLY)) ok = false;
   return ok;
}

// True when `rva` names a byte inside an executable section of the image.
bool rva_in_executable_section(const IMAGE_NT_HEADERS64 &nt, DWORD rva)
{
   const auto *section = IMAGE_FIRST_SECTION(&nt);
   for (WORD i = 0; i < nt.FileHeader.NumberOfSections; ++i, ++section) {
      const DWORD span = section->Misc.VirtualSize ? section->Misc.VirtualSize
         : section->SizeOfRawData;
      if ((section->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0 || span == 0) continue;
      if (rva >= section->VirtualAddress && rva - section->VirtualAddress < span) return true;
   }
   return false;
}

// The loader owns TLS: it assigns an index, gives every thread a block copied
// from the template, and runs the callbacks.  A manual map has no loader, so
// the index and one block per thread alive at map time are installed here.
// Threads created afterwards are not covered - their slot reads zero - which is
// the same gap the image has without this; what changes is that the running
// threads no longer read a TLS slot that belongs to another module.
bool install_tls(HANDLE process, DWORD pid, std::uint64_t remoteBase,
   const IMAGE_NT_HEADERS64 &nt, const std::vector<std::uint8_t> &image)
{
   const auto &dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
   if (dir.VirtualAddress == 0) return true;
   if (dir.VirtualAddress >= image.size()
      || sizeof(IMAGE_TLS_DIRECTORY64) > image.size() - dir.VirtualAddress)
      return false;
   IMAGE_TLS_DIRECTORY64 tls{};
   std::memcpy(&tls, image.data() + dir.VirtualAddress, sizeof(tls));

   // The image vector is already relocated onto remoteBase, so the TLS
   // directory's VAs name the remote image; resolve against remoteBase first.
   // The preferred-base form stays as a fallback for a directory whose fields
   // had no relocation entries.
   const std::uint64_t preferred = nt.OptionalHeader.ImageBase;
   const auto rva_of = [preferred, remoteBase, imageBytes = image.size()](std::uint64_t address) -> std::uint64_t {
      if (address >= remoteBase && address - remoteBase < imageBytes) return address - remoteBase;
      return address >= preferred ? address - preferred : ~0ull;
   };
   std::size_t templateSize = 0;
   if (tls.EndAddressOfRawData > tls.StartAddressOfRawData)
      templateSize = static_cast<std::size_t>(tls.EndAddressOfRawData - tls.StartAddressOfRawData);
   const std::size_t blockSize = templateSize + static_cast<std::size_t>(tls.SizeOfZeroFill);
   const std::uint64_t indexRva = rva_of(tls.AddressOfIndex);
   if (indexRva == ~0ull || indexRva > image.size()
      || sizeof(DWORD) > image.size() - indexRva)
      return false;
   if (blockSize == 0) return true;
   if (blockSize > 0x10000) return false;
   const std::uint64_t templateRva = rva_of(tls.StartAddressOfRawData);
   if (templateRva == ~0ull || templateRva > image.size()
      || templateSize > image.size() - templateRva)
      return false;

   // The thread list is read first: a free index is one no thread uses.
   struct ThreadBasic {
      LONG exitStatus;
      ULONG padding;
      void *teb;
      HANDLE uniqueProcess;
      HANDLE uniqueThread;
      ULONG_PTR affinity;
      LONG priority;
      LONG basePriority;
   };
   static_assert(sizeof(ThreadBasic) == 48, "THREAD_BASIC_INFORMATION layout");
   using QueryThreadFn = LONG (NTAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);
   const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
   const auto queryThread = ntdll == nullptr ? nullptr : reinterpret_cast<QueryThreadFn>(
      GetProcAddress(ntdll, "NtQueryInformationThread"));
   if (queryThread == nullptr) return false;
   std::vector<std::uint64_t> tebs;
   const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
   if (snapshot == INVALID_HANDLE_VALUE) return false;
   THREADENTRY32 threadEntry{};
   threadEntry.dwSize = sizeof(threadEntry);
   if (Thread32First(snapshot, &threadEntry)) {
      do {
         if (threadEntry.th32OwnerProcessID != pid) continue;
         Handle thread(OpenThread(THREAD_QUERY_INFORMATION, FALSE, threadEntry.th32ThreadID));
         if (!thread) continue;
         ThreadBasic basic{};
         if (queryThread(thread.get(), 0 /* ThreadBasicInformation */, &basic, sizeof(basic),
                nullptr) < 0 || basic.teb == nullptr)
            continue;
         tebs.push_back(reinterpret_cast<std::uint64_t>(basic.teb));
      } while (Thread32Next(snapshot, &threadEntry));
   }
   CloseHandle(snapshot);
   if (tebs.empty()) return false;

   // x64 TEB layout: the 64 static TLS slots.
   constexpr std::uint64_t kTebTlsSlots = 0x1480;

   DWORD index = 0;
   if (!read_remote(process, reinterpret_cast<void *>(static_cast<std::uintptr_t>(
          remoteBase + indexRva)), &index, sizeof(index)))
      return false;
   if (index >= 64) return false;   // expanded index: not ours to manage
   if (index == 0) {
      // No index yet: take the highest slot no thread uses.  The loader hands
      // out the lowest clear bit first, so the top of the array is the least
      // likely to be claimed by a later load.
      for (DWORD candidate = 63; candidate >= 1 && index == 0; --candidate) {
         bool used = false;
         for (std::uint64_t teb : tebs) {
            std::uint64_t value = 0;
            if (!read_remote(process, reinterpret_cast<void *>(static_cast<std::uintptr_t>(
                   teb + kTebTlsSlots + candidate * 8)), &value, sizeof(value))
               || value != 0) {
               used = true;
               break;
            }
         }
         if (!used) index = candidate;
      }
      if (index == 0) {
         log("MANUALMAP tls-no-free-index threads=%zu\n", tebs.size());
         return true;
      }
      if (!write_remote(process, reinterpret_cast<void *>(static_cast<std::uintptr_t>(
             remoteBase + indexRva)), &index, sizeof(index)))
         return false;
   }

   std::size_t installed = 0;
   for (std::uint64_t teb : tebs) {
      const std::uint64_t at = teb + kTebTlsSlots + index * 8;
      std::uint64_t current = 0;
      // A slot already taken belongs to a thread that has a block (a re-arm, or
      // another mapper): allocating one first would leak it on every pass.
      if (!read_remote(process, reinterpret_cast<void *>(static_cast<std::uintptr_t>(at)),
             &current, sizeof(current)) || current != 0)
         continue;
      // One block per thread: thread_local state is per thread by definition.
      auto *block = static_cast<std::uint8_t *>(VirtualAllocEx(process, nullptr, blockSize,
         MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
      if (block == nullptr) continue;
      if (templateSize != 0
         && !write_remote(process, block, image.data() + templateRva, templateSize)) {
         VirtualFreeEx(process, block, 0, MEM_RELEASE);
         continue;
      }
      const std::uint64_t value = reinterpret_cast<std::uint64_t>(block);
      if (write_remote(process, reinterpret_cast<void *>(static_cast<std::uintptr_t>(at)),
             &value, sizeof(value)))
         ++installed;
      else
         VirtualFreeEx(process, block, 0, MEM_RELEASE);
   }
   log("MANUALMAP tls index=%lu block=0x%llx threads=%zu installed=%zu\n",
      static_cast<unsigned long>(index),
      static_cast<unsigned long long>(blockSize),
      tebs.size(), installed);
   return true;
}

// ── resolve d3d11/dxgi hook targets in the injector ──────────────────────────
// Resolving the vtables here (in our own process) keeps the target free of a
// probe window and device.  Only the resulting code addresses cross into it.
// d3d11.dll and dxgi.dll come from the same files in every process, so a vtable
// entry's module RVA plus the target module's base is the exact target address.
using D3D11CreateDeviceAndSwapChain_t = HRESULT (WINAPI *)(IDXGIAdapter *, D3D_DRIVER_TYPE,
   HMODULE, UINT, const D3D_FEATURE_LEVEL *, UINT, UINT, const DXGI_SWAP_CHAIN_DESC *,
   IDXGISwapChain **, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);

HMODULE owning_module(void *address)
{
   HMODULE module = nullptr;
   if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
      | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(address), &module))
      return nullptr;
   return module;
}

std::uintptr_t remote_module_base(DWORD pid, const wchar_t *name)
{
   Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid));
   if (!snapshot) return 0;
   MODULEENTRY32W entry{};
   entry.dwSize = sizeof(entry);
   if (!Module32FirstW(snapshot.get(), &entry)) return 0;
   do {
      if (_wcsicmp(entry.szModule, name) == 0)
         return reinterpret_cast<std::uintptr_t>(entry.modBaseAddr);
   } while (Module32NextW(snapshot.get(), &entry));
   return 0;
}

// Resolve an export inside the target's own build of a module.  RVA translation
// only holds between identical files, and the client maps its own dxgi, so the
// address is read from that module's export table instead of ours.
bool remote_export_address(DWORD pid, const wchar_t *module, const char *name, DWORD64 *out)
{
   const std::uintptr_t base = remote_module_base(pid, module);
   if (!base) return false;
   Handle process(OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
   if (!process) return false;
   std::uint8_t head[0x1000]{};
   SIZE_T got = 0;
   if (!ReadProcessMemory(process.get(), reinterpret_cast<LPCVOID>(base), head, sizeof(head), &got)
      || got < 0x100) return false;
   const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(head);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0
       || static_cast<std::size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > sizeof(head))
      return false;
   const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(head + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
   const DWORD exportRva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
   const DWORD exportSize = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].Size;
   if (exportRva == 0 || exportSize == 0 || exportSize > 0x20000) return false;
   std::vector<std::uint8_t> dir(exportSize);
   if (!ReadProcessMemory(process.get(), reinterpret_cast<LPCVOID>(base + exportRva), dir.data(),
          exportSize, &got) || got != exportSize) return false;
   const auto *exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY *>(dir.data());
   if (exports->NumberOfNames == 0 || exports->NumberOfNames > 0x8000
      || exports->NumberOfFunctions == 0 || exports->NumberOfFunctions > 0x8000) return false;
   const std::size_t nameCount = exports->NumberOfNames;
   std::vector<DWORD> nameRvas(nameCount);
   std::vector<WORD> nameOrdinals(nameCount);
   std::vector<DWORD> functions(exports->NumberOfFunctions);
   if (!ReadProcessMemory(process.get(), reinterpret_cast<LPCVOID>(base + exports->AddressOfNames),
          nameRvas.data(), nameCount * sizeof(DWORD), &got) || got != nameCount * sizeof(DWORD)) return false;
   if (!ReadProcessMemory(process.get(), reinterpret_cast<LPCVOID>(base + exports->AddressOfNameOrdinals),
          nameOrdinals.data(), nameCount * sizeof(WORD), &got) || got != nameCount * sizeof(WORD)) return false;
   if (!ReadProcessMemory(process.get(), reinterpret_cast<LPCVOID>(base + exports->AddressOfFunctions),
          functions.data(), functions.size() * sizeof(DWORD), &got)
      || got != functions.size() * sizeof(DWORD)) return false;
   for (std::size_t i = 0; i < nameCount; ++i) {
      if (nameRvas[i] == 0) continue;
      char symbol[128]{};
      if (!ReadProcessMemory(process.get(), reinterpret_cast<LPCVOID>(base + nameRvas[i]), symbol,
             sizeof(symbol) - 1, &got) || got == 0) continue;
      if (std::strcmp(symbol, name) != 0) continue;
      const WORD ordinal = nameOrdinals[i];
      if (ordinal >= functions.size()) return false;
      const DWORD rva = functions[ordinal];
      if (rva == 0 || (rva >= exportRva && rva < exportRva + exportSize)) return false; // forwarder
      *out = static_cast<DWORD64>(base + rva);
      return true;
   }
   return false;
}

// ── external swapchain discovery ──────────────────────────────────────────
// The vtable-swap route needs the live IDXGISwapChain object, not its code.
// Every COM object begins with a pointer to its vtable, and IDXGISwapChain's
// Present sits at slot 8, so the vtable base is Present - 8 * 8.  A private
// page holding that exact pointer is a swapchain candidate.  Read-only: no
// code page is written, nothing is allocated in the target.
// Any COM object whose vtable lives inside dxgi is a candidate; the vtable is
// accepted only when its Present slot begins with dxgi's real prologue, which
// identifies the swapchain class without assuming a single vtable address (a
// chain created through IDXGIFactory can use a different class than one made by
// D3D11CreateDeviceAndSwapChain).
// The Present prologue differs per Windows build, and a hard-coded one matches
// only the build it was written on (measured: zero hits on a real swapchain on
// this machine).  The injector already stands up a probe swapchain against the
// system dxgi the client forwards to, so its slot 8 is the exact signature to
// look for.  Until that probe runs, the constant below is a last resort.
static unsigned char g_presentHead[8] = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74 };
static bool g_presentHeadMeasured = false;
// Where the last scan lost its candidates, reported by the caller.
// Set when Present was read out of the target's own chain: the object holding
// that chain is already known, so the later scan does not have to re-derive it.
static DWORD64 g_chainObject = 0;
static std::size_t g_scanTables = 0;
// Swapchain candidate objects, carried from the scan helper's caller to the
// mode-20 installer.  The installer has to try each of them until frames come
// through the new entry, and the two live in different blocks.
static DWORD64 g_candidateObjects[8]{};
static std::size_t g_candidateCount = 0;
static std::size_t g_scanSlots = 0;
static std::size_t g_scanMatched = 0;

static void set_present_signature(const void *present)
{
   if (present == nullptr) return;
   std::memcpy(g_presentHead, present, sizeof(g_presentHead));
   g_presentHeadMeasured = true;
   log("MANUALMAP present-signature %02x %02x %02x %02x %02x %02x %02x %02x\n",
      g_presentHead[0], g_presentHead[1], g_presentHead[2], g_presentHead[3],
      g_presentHead[4], g_presentHead[5], g_presentHead[6], g_presentHead[7]);
}

// Every address in the target holding `needle` as a qword, up to `max`.
static std::size_t find_qword_addresses(HANDLE process, DWORD64 needle,
   DWORD64 *out, std::size_t max)
{
   if (process == nullptr || needle == 0 || out == nullptr || max == 0) return 0;
   static unsigned char chunk[1 << 20];
   const std::size_t kScanCap = 6ull * 1024ull * 1024ull * 1024ull;
   std::size_t scanned = 0;
   std::size_t found = 0;
   SYSTEM_INFO system{};
   GetSystemInfo(&system);
   DWORD64 address = reinterpret_cast<DWORD64>(system.lpMinimumApplicationAddress);
   const DWORD64 ceiling = reinterpret_cast<DWORD64>(system.lpMaximumApplicationAddress);
   while (address < ceiling && found < max && scanned < kScanCap) {
      MEMORY_BASIC_INFORMATION region{};
      if (VirtualQueryEx(process, reinterpret_cast<LPCVOID>(address), &region, sizeof(region))
          != sizeof(region)) break;
      const DWORD64 base = reinterpret_cast<DWORD64>(region.BaseAddress);
      const DWORD64 end = base + region.RegionSize;
      const bool readable = region.State == MEM_COMMIT
         && (region.Type == MEM_PRIVATE || region.Type == MEM_MAPPED)
         && (region.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY
             | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0
         && (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0;
      if (!readable || region.RegionSize == 0) {
         address = end > address ? end : address + 0x1000;
         continue;
      }
      for (DWORD64 offset = 0; offset < region.RegionSize && found < max;
           offset += sizeof(chunk)) {
         const DWORD64 remaining = region.RegionSize - offset;
         const std::size_t want = remaining < sizeof(chunk)
            ? static_cast<std::size_t>(remaining) : sizeof(chunk);
         SIZE_T got = 0;
         if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + offset), chunk, want, &got)
             || got < 8) continue;
         scanned += got;
         for (SIZE_T i = 0; i + 8 <= got && found < max; i += 8) {
            DWORD64 value = 0;
            std::memcpy(&value, chunk + i, 8);
            if (value != needle) continue;
            out[found++] = base + offset + i;
         }
      }
      address = end > address ? end : address + 0x1000;
   }
   return found;
}

// The vtable of a swapchain is not necessarily inside dxgi - the kit's dxgi
// proxy wraps the chain in its own class and keeps the table in a private heap
// page, which the prologue scan below rejects by construction.  The mapper
// already knows Present's address, so nothing has to be guessed: the qword
// equal to Present is vtable slot 8, and the qword equal to that slot's own
// address is the object's first field.  Exact pointer identity, no byte
// heuristics, works for wrapped chains.
static std::size_t scan_swapchain_for_present(HANDLE process, DWORD64 present,
   DWORD64 *out, DWORD64 *outSlot, DWORD64 *outRef, std::size_t max)
{
   if (process == nullptr || present == 0 || out == nullptr || outSlot == nullptr
       || outRef == nullptr || max == 0) return 0;
   DWORD64 slots[32]{};
   const std::size_t slotHits = find_qword_addresses(process, present, slots, 32);
   log("MANUALMAP swapchain-present-scan slots=%zu\n", slotHits);
   std::size_t found = 0;
   for (std::size_t i = 0; i < slotHits && found < max; ++i) {
      if (slots[i] < 8 * 8) continue;
      const DWORD64 table = slots[i] - 8 * 8;
      DWORD64 objects[8]{};
      const std::size_t objectHits = find_qword_addresses(process, table, objects, 8);
      for (std::size_t j = 0; j < objectHits && found < max; ++j) {
         DWORD64 refCount = 0;
         SIZE_T refGot = 0;
         ReadProcessMemory(process, reinterpret_cast<LPCVOID>(objects[j] + 8),
            &refCount, sizeof(refCount), &refGot);
         out[found] = objects[j];
         outSlot[found] = slots[i];
         outRef[found] = refGot == sizeof(refCount) ? refCount : 0;
         log("MANUALMAP swapchain-table=0x%llx object=0x%llx ref=%llu\n",
            static_cast<unsigned long long>(table),
            static_cast<unsigned long long>(objects[j]),
            static_cast<unsigned long long>(outRef[found]));
         ++found;
      }
   }
   return found;
}

// When the chain is wrapped by the kit's dxgi proxy, its vtable is a heap copy
// whose entries point into the proxy's own image while the table itself is not
// in it.  A vtable is still recognisable by its shape: a run of consecutive
// qwords all pointing into the same module.  The object holding the run's base
// is the swapchain, and slot 8 of that run is Present.
static DWORD64 discover_present_from_vtable(HANDLE process, DWORD64 dxgiBase,
   DWORD64 dxgiSpan, DWORD64 *swapchain)
{
   if (swapchain) *swapchain = 0;
   if (process == nullptr || dxgiBase == 0 || dxgiSpan == 0) return 0;
   struct Hit { DWORD64 address; DWORD64 value; };
   static Hit hits[2048];
   std::size_t count = 0;
   static unsigned char chunk[1 << 20];
   const DWORD64 dxgiEnd = dxgiBase + dxgiSpan;
   const std::size_t kScanCap = 6ull * 1024ull * 1024ull * 1024ull;
   std::size_t scanned = 0;
   SYSTEM_INFO system{};
   GetSystemInfo(&system);
   DWORD64 address = reinterpret_cast<DWORD64>(system.lpMinimumApplicationAddress);
   const DWORD64 ceiling = reinterpret_cast<DWORD64>(system.lpMaximumApplicationAddress);
   while (address < ceiling && count < 2048 && scanned < kScanCap) {
      MEMORY_BASIC_INFORMATION region{};
      if (VirtualQueryEx(process, reinterpret_cast<LPCVOID>(address), &region, sizeof(region))
          != sizeof(region)) break;
      const DWORD64 base = reinterpret_cast<DWORD64>(region.BaseAddress);
      const DWORD64 end = base + region.RegionSize;
      const bool readable = region.State == MEM_COMMIT
         && (region.Type == MEM_PRIVATE || region.Type == MEM_MAPPED)
         && (region.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY
             | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0
         && (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0;
      if (!readable || region.RegionSize == 0) {
         address = end > address ? end : address + 0x1000;
         continue;
      }
      for (DWORD64 offset = 0; offset < region.RegionSize && count < 2048;
           offset += sizeof(chunk)) {
         const DWORD64 remaining = region.RegionSize - offset;
         const std::size_t want = remaining < sizeof(chunk)
            ? static_cast<std::size_t>(remaining) : sizeof(chunk);
         SIZE_T got = 0;
         if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + offset), chunk, want, &got)
             || got < 8) continue;
         scanned += got;
         for (SIZE_T i = 0; i + 8 <= got && count < 2048; i += 8) {
            DWORD64 value = 0;
            std::memcpy(&value, chunk + i, 8);
            if (value < dxgiBase || value >= dxgiEnd) continue;
            hits[count].address = base + offset + i;
            hits[count].value = value;
            ++count;
         }
      }
      address = end > address ? end : address + 0x1000;
   }
   // A wrapped chain keeps only Present (slot 8) inside dxgi - the proxy's
   // other methods come from elsewhere - so a run of same-module pointers never
   // forms.  Instead every dxgi pointer in the heap is treated as a possible
   // slot 8: the table is 64 bytes below it, and the object holding that table
   // address is a swapchain candidate.  The one with the highest refcount wins.
   log("MANUALMAP vtable-run pointers=%zu\n", count);
   DWORD64 bestObject = 0;
   DWORD64 bestPresent = 0;
   DWORD64 bestRef = 0;
   for (std::size_t i = 0; i < count; ++i) {
      if (hits[i].address < 8 * 8) continue;
      const DWORD64 table = hits[i].address - 8 * 8;
      DWORD64 objects[8]{};
      const std::size_t objectHits = find_qword_addresses(process, table, objects, 8);
      for (std::size_t j = 0; j < objectHits; ++j) {
         // A qword equal to the table address can sit in any heap block, and the
         // field after it is not always a refcount.  A real COM object's table
         // is eight code pointers, and on x64 every loaded module lives in the
         // 0x7ff0_0000_0000 band, so a table with fewer than three of those is
         // not an object and swapping it would kill the client.
         DWORD64 entries[8]{};
         SIZE_T entryGot = 0;
         if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(table), entries,
                sizeof(entries), &entryGot) || entryGot != sizeof(entries))
            continue;
         unsigned moduleEntries = 0;
         for (int slot = 0; slot < 8; ++slot)
            if (entries[slot] >= 0x7ff000000000ULL && entries[slot] < 0x800000000000ULL)
               ++moduleEntries;
         if (moduleEntries < 3) {
            log("MANUALMAP vtable-reject object=0x%llx table=0x%llx module=%u\n",
               static_cast<unsigned long long>(objects[j]),
               static_cast<unsigned long long>(table), moduleEntries);
            continue;
         }
         DWORD64 refCount = 0;
         SIZE_T refGot = 0;
         if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(objects[j] + 8),
                &refCount, sizeof(refCount), &refGot) || refGot != sizeof(refCount))
            continue;
         log("MANUALMAP vtable-candidate object=0x%llx table=0x%llx present=0x%llx module=%u ref=%llu\n",
            static_cast<unsigned long long>(objects[j]),
            static_cast<unsigned long long>(table),
            static_cast<unsigned long long>(hits[i].value), moduleEntries,
            static_cast<unsigned long long>(refCount));
         if (moduleEntries >= bestRef) {
            bestRef = moduleEntries;
            bestObject = objects[j];
            bestPresent = hits[i].value;
         }
      }
   }
   if (bestObject == 0) return 0;
   if (swapchain) *swapchain = bestObject;
   log("MANUALMAP vtable-run object=0x%llx present=0x%llx ref=%llu\n",
      static_cast<unsigned long long>(bestObject),
      static_cast<unsigned long long>(bestPresent),
      static_cast<unsigned long long>(bestRef));
   return bestPresent;
}

static std::size_t scan_swapchain_candidates(HANDLE process, DWORD64 dxgiBase,
   DWORD64 dxgiSpan, DWORD64 present, DWORD64 *out, DWORD64 *outSlot,
   DWORD64 *outRef, std::size_t max, std::size_t *scannedOut = nullptr)
{
   if (scannedOut != nullptr) *scannedOut = 0;
   if (process == nullptr || dxgiBase == 0 || out == nullptr || max == 0) return 0;
   (void)present; // selection compares against it at the call site
   const DWORD64 dxgiEnd = dxgiBase + dxgiSpan;
   static unsigned char chunk[1 << 20];
   // Roblox keeps its heaps high in the address space; a small cap stops the
   // walk in the low, unused half and reports a meaningless zero.
   const std::size_t kScanCap = 6ull * 1024ull * 1024ull * 1024ull;
   std::size_t scanned = 0;
   std::size_t found = 0;
   // Which filter is eating the candidates: a qword into dxgi, a slot8 that
   // lands in dxgi, or the prologue compare.  A zero at the first stage means
   // the object is not in a region this walk reads at all.
   g_scanTables = 0;
   g_scanSlots = 0;
   g_scanMatched = 0;
   std::size_t regions = 0;
   std::size_t readFailures = 0;
   SYSTEM_INFO system{};
   GetSystemInfo(&system);
   DWORD64 address = reinterpret_cast<DWORD64>(system.lpMinimumApplicationAddress);
   const DWORD64 ceiling = reinterpret_cast<DWORD64>(system.lpMaximumApplicationAddress);
   while (address < ceiling && found < max && scanned < kScanCap) {
      MEMORY_BASIC_INFORMATION region{};
      if (VirtualQueryEx(process, reinterpret_cast<LPCVOID>(address), &region, sizeof(region))
          != sizeof(region)) break;
      const DWORD64 base = reinterpret_cast<DWORD64>(region.BaseAddress);
      const DWORD64 end = base + region.RegionSize;
      const bool readable = region.State == MEM_COMMIT
         && (region.Type == MEM_PRIVATE || region.Type == MEM_MAPPED)
         && (region.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY
             | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0
         && (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0;
      if (!readable || region.RegionSize == 0) {
         address = end > address ? end : address + 0x1000;
         continue;
      }
      ++regions;
      for (DWORD64 offset = 0; offset < region.RegionSize && found < max
              && scanned < kScanCap; offset += sizeof(chunk)) {
         const DWORD64 remaining = region.RegionSize - offset;
         const std::size_t want = remaining < sizeof(chunk)
            ? static_cast<std::size_t>(remaining) : sizeof(chunk);
         SIZE_T got = 0;
         if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + offset), chunk, want, &got)
             || got < 8) {
            ++readFailures;
            continue;
         }
         scanned += got;
         if ((scanned & 0x0FFFFFFF) < got) // roughly every 256 MB
            log("MANUALMAP swapchain-scan progress bytes=%llu regions=%zu hits=%zu\n",
               static_cast<unsigned long long>(scanned), regions, found);
         for (SIZE_T i = 0; i + 8 <= got; i += 8) {
            DWORD64 value = 0;
            std::memcpy(&value, chunk + i, 8);
            if (value < dxgiBase || value >= dxgiEnd) continue;
            ++g_scanTables;
            DWORD64 presentSlot = 0;
            SIZE_T slotGot = 0;
            if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(value + 8 * 8),
                   &presentSlot, sizeof(presentSlot), &slotGot)
                || slotGot != sizeof(presentSlot) || presentSlot < 0x10000) continue;
            if (presentSlot >= dxgiBase && presentSlot < dxgiEnd) ++g_scanSlots;
            unsigned char head[8]{};
            SIZE_T headGot = 0;
            if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(presentSlot),
                   head, sizeof(head), &headGot)
                || headGot != sizeof(head)) continue;
            if (std::memcmp(head, g_presentHead, sizeof(head)) != 0) continue;
            ++g_scanMatched;
            DWORD64 refCount = 0;
            SIZE_T refGot = 0;
            ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + offset + i + 8),
               &refCount, sizeof(refCount), &refGot);
            outSlot[found] = presentSlot;
            outRef[found] = refCount;
            out[found++] = base + offset + i;
            if (found >= max) break;
         }
      }
      address = end > address ? end : address + 0x1000;
   }
   log("MANUALMAP swapchain-scan stats regions=%zu bytes=%llu readfail=%zu dxgi=0x%llx span=%llu\n",
      regions, static_cast<unsigned long long>(scanned), readFailures,
      static_cast<unsigned long long>(dxgiBase), static_cast<unsigned long long>(dxgiSpan));
   if (scannedOut != nullptr) *scannedOut = scanned;
   return found;
}

// A game-side Present hook copies the swapchain vtable into a private page and
// redirects slot 8 to its own code.  The live object then points at that copy,
// so the prologue scan above (which requires the table inside dxgi) sees
// nothing.  Recognise the copy by its shape: slots 9..12 still point into dxgi
// and the whole table is executable, then find the object whose first qword
// is that table address.
static DWORD64 discover_copied_swapchain(HANDLE process, DWORD64 dxgiBase, DWORD64 dxgiSpan,
   DWORD64 *swapchain)
{
   if (swapchain) *swapchain = 0;
   if (process == nullptr || dxgiBase == 0 || dxgiSpan == 0) return 0;
   const DWORD64 dxgiEnd = dxgiBase + dxgiSpan;
   static unsigned char chunk[1 << 20];
   const std::size_t kScanCap = 6ull * 1024ull * 1024ull * 1024ull;
   std::size_t scanned = 0;
   DWORD64 table = 0;
   DWORD64 presentSlot = 0;
   SYSTEM_INFO system{};
   GetSystemInfo(&system);
   DWORD64 address = reinterpret_cast<DWORD64>(system.lpMinimumApplicationAddress);
   const DWORD64 ceiling = reinterpret_cast<DWORD64>(system.lpMaximumApplicationAddress);
   while (address < ceiling && scanned < kScanCap && table == 0) {
      MEMORY_BASIC_INFORMATION region{};
      if (VirtualQueryEx(process, reinterpret_cast<LPCVOID>(address), &region, sizeof(region))
          != sizeof(region)) break;
      const DWORD64 base = reinterpret_cast<DWORD64>(region.BaseAddress);
      const DWORD64 end = base + region.RegionSize;
      const bool readable = region.State == MEM_COMMIT
         && (region.Type == MEM_PRIVATE || region.Type == MEM_MAPPED)
         && (region.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY
             | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0
         && (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0;
      if (!readable || region.RegionSize == 0) {
         address = end > address ? end : address + 0x1000;
         continue;
      }
      for (DWORD64 offset = 0; offset < region.RegionSize && table == 0;
           offset += sizeof(chunk)) {
         const DWORD64 remaining = region.RegionSize - offset;
         const std::size_t want = remaining < sizeof(chunk)
            ? static_cast<std::size_t>(remaining) : sizeof(chunk);
         SIZE_T got = 0;
         if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + offset), chunk, want, &got)
             || got < 8) continue;
         scanned += got;
         for (SIZE_T i = 0; i + 32 <= got; i += 8) {
            DWORD64 value = 0;
            std::memcpy(&value, chunk + i, 8);
            if (value < dxgiBase || value >= dxgiEnd) continue;
            DWORD64 next[3]{};
            std::memcpy(next, chunk + i + 8, sizeof(next));
            if (next[0] < dxgiBase || next[0] >= dxgiEnd
                || next[1] < dxgiBase || next[1] >= dxgiEnd
                || next[2] < dxgiBase || next[2] >= dxgiEnd) continue;
            const DWORD64 addressOfSlot = base + offset + i;
            if (addressOfSlot < 9 * 8) continue;
            const DWORD64 candidate = addressOfSlot - 9 * 8;
            MEMORY_BASIC_INFORMATION tableRegion{};
            if (VirtualQueryEx(process, reinterpret_cast<LPCVOID>(candidate), &tableRegion,
                   sizeof(tableRegion)) != sizeof(tableRegion)
                || tableRegion.State != MEM_COMMIT || tableRegion.Type != MEM_PRIVATE) continue;
            DWORD64 slots[13]{};
            SIZE_T slotsGot = 0;
            if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(candidate), slots,
                   sizeof(slots), &slotsGot) || slotsGot != sizeof(slots)) continue;
            bool ok = true;
            for (int s = 0; s <= 8 && ok; ++s) {
               if (slots[s] < 0x10000) { ok = false; break; }
               MEMORY_BASIC_INFORMATION codeRegion{};
               ok = VirtualQueryEx(process, reinterpret_cast<LPCVOID>(slots[s]), &codeRegion,
                       sizeof(codeRegion)) == sizeof(codeRegion)
                  && codeRegion.State == MEM_COMMIT
                  && (codeRegion.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0
                  && (codeRegion.Protect & 0xF0) != 0;
            }
            if (!ok) continue;
            table = candidate;
            presentSlot = slots[8];
            break;
         }
      }
      address = end > address ? end : address + 0x1000;
   }
   if (table == 0) return 0;
   scanned = 0;
   address = reinterpret_cast<DWORD64>(system.lpMinimumApplicationAddress);
   DWORD64 object = 0;
   while (address < ceiling && scanned < kScanCap && object == 0) {
      MEMORY_BASIC_INFORMATION region{};
      if (VirtualQueryEx(process, reinterpret_cast<LPCVOID>(address), &region, sizeof(region))
          != sizeof(region)) break;
      const DWORD64 base = reinterpret_cast<DWORD64>(region.BaseAddress);
      const DWORD64 end = base + region.RegionSize;
      const bool readable = region.State == MEM_COMMIT && region.Type == MEM_PRIVATE
         && (region.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY
             | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0
         && (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0;
      if (!readable || region.RegionSize == 0) {
         address = end > address ? end : address + 0x1000;
         continue;
      }
      for (DWORD64 offset = 0; offset < region.RegionSize && object == 0;
           offset += sizeof(chunk)) {
         const DWORD64 remaining = region.RegionSize - offset;
         const std::size_t want = remaining < sizeof(chunk)
            ? static_cast<std::size_t>(remaining) : sizeof(chunk);
         SIZE_T got = 0;
         if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + offset), chunk, want, &got)
             || got < 8) continue;
         scanned += got;
         for (SIZE_T i = 0; i + 8 <= got; i += 8) {
            DWORD64 value = 0;
            std::memcpy(&value, chunk + i, 8);
            if (value != table) continue;
            DWORD64 second = 0;
            SIZE_T secondGot = 0;
            const DWORD64 candidate = base + offset + i;
            if (ReadProcessMemory(process, reinterpret_cast<LPCVOID>(candidate + 8), &second,
                   sizeof(second), &secondGot) && secondGot == sizeof(second)
                && second >= dxgiBase && second < dxgiEnd) {
               object = candidate;
               break;
            }
         }
      }
      address = end > address ? end : address + 0x1000;
   }
   if (object == 0) return 0;
   if (swapchain) *swapchain = object;
   log("MANUALMAP copied-swapchain table=0x%llx object=0x%llx present=0x%llx\n",
      static_cast<unsigned long long>(table),
      static_cast<unsigned long long>(object),
      static_cast<unsigned long long>(presentSlot));
   return presentSlot;
}

// ── object fingerprinting ────────────────────────────────────────────────
// Finds live objects whose method table is inside a module and whose two
// identifying slots hold the functions already resolved for that module.  No
// offsets: the slots are the shipped export translations.
static std::size_t scan_vtable_fingerprint(HANDLE process, DWORD64 moduleBase,
   DWORD64 moduleSpan, DWORD64 slotA, DWORD64 slotB, DWORD64 *out, std::size_t max)
{
   if (process == nullptr || moduleBase == 0 || out == nullptr || max == 0) return 0;
   const DWORD64 moduleEnd = moduleBase + moduleSpan;
   static unsigned char chunk[1 << 20];
   SYSTEM_INFO system{};
   GetSystemInfo(&system);
   DWORD64 address = reinterpret_cast<DWORD64>(system.lpMinimumApplicationAddress);
   const DWORD64 ceiling = reinterpret_cast<DWORD64>(system.lpMaximumApplicationAddress);
   std::size_t found = 0;
   std::size_t candidates = 0;
   while (address < ceiling && found < max) {
      MEMORY_BASIC_INFORMATION region{};
      if (VirtualQueryEx(process, reinterpret_cast<LPCVOID>(address), &region, sizeof(region))
          != sizeof(region)) break;
      const DWORD64 base = reinterpret_cast<DWORD64>(region.BaseAddress);
      const DWORD64 end = base + region.RegionSize;
      const bool readable = region.State == MEM_COMMIT
         && (region.Type == MEM_PRIVATE || region.Type == MEM_MAPPED)
         && (region.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY
             | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0
         && (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0;
      if (!readable || region.RegionSize == 0) {
         address = end > address ? end : address + 0x1000;
         continue;
      }
      for (DWORD64 offset = 0; offset < region.RegionSize && found < max; offset += sizeof(chunk)) {
         const DWORD64 remaining = region.RegionSize - offset;
         const std::size_t want = remaining < sizeof(chunk)
            ? static_cast<std::size_t>(remaining) : sizeof(chunk);
         SIZE_T got = 0;
         if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + offset), chunk, want, &got)
             || got < 8) continue;
         for (SIZE_T i = 0; i + 8 <= got; i += 8) {
            DWORD64 value = 0;
            std::memcpy(&value, chunk + i, 8);
            if (value < moduleBase || value >= moduleEnd) continue;
            ++candidates;
            std::uint64_t slots[16]{};
            SIZE_T slotGot = 0;
            if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(value), slots,
                   sizeof(slots), &slotGot) || slotGot != sizeof(slots)) continue;
            if (slots[12] != slotB || slots[13] != slotA) continue;
            out[found++] = base + offset + i;
            if (found >= max) break;
         }
      }
      address = end > address ? end : address + 0x1000;
   }
   log("MANUALMAP fingerprint stats candidates=%zu objects=%zu\n", candidates, found);
   return found;
}

// ── wrapper discovery ─────────────────────────────────────────────────────
// The D3D swapchain's own table is policed by the client, so a hook has to land
// on the game-side wrapper instead.  The client stores the swapchain pointer
// as a field of that wrapper, and the wrapper begins with a pointer to a table
// inside the client's module, so the reference graph identifies it without any
// per-build offset: find pointers to the swapchain, then walk back to the
// nearest 16-byte-aligned head that points into the client's image.
struct WrapperHit {
   DWORD64 base;
   DWORD64 table;
   DWORD64 offset;
};

static std::size_t scan_swapchain_references(HANDLE process, DWORD64 swapchain,
   DWORD64 gameBase, DWORD64 gameSpan, WrapperHit *out, std::size_t max,
   std::size_t *scannedOut = nullptr)
{
   if (scannedOut != nullptr) *scannedOut = 0;
   if (process == nullptr || swapchain == 0 || gameBase == 0 || out == nullptr || max == 0) return 0;
   static unsigned char chunk[1 << 20];
   const std::size_t kScanCap = 6ull * 1024ull * 1024ull * 1024ull;
   SYSTEM_INFO system{};
   GetSystemInfo(&system);
   DWORD64 address = reinterpret_cast<DWORD64>(system.lpMinimumApplicationAddress);
   const DWORD64 ceiling = reinterpret_cast<DWORD64>(system.lpMaximumApplicationAddress);
   std::size_t found = 0;
   std::size_t references = 0;
   std::size_t scanned = 0;
   std::size_t regions = 0;
   while (address < ceiling && found < max && scanned < kScanCap) {
      MEMORY_BASIC_INFORMATION region{};
      if (VirtualQueryEx(process, reinterpret_cast<LPCVOID>(address), &region, sizeof(region))
          != sizeof(region)) break;
      const DWORD64 base = reinterpret_cast<DWORD64>(region.BaseAddress);
      const DWORD64 end = base + region.RegionSize;
      const bool readable = region.State == MEM_COMMIT
         && (region.Type == MEM_PRIVATE || region.Type == MEM_MAPPED)
         && (region.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY
             | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0
         && (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0;
      if (!readable || region.RegionSize == 0) {
         address = end > address ? end : address + 0x1000;
         continue;
      }
      ++regions;
      for (DWORD64 offset = 0; offset < region.RegionSize && found < max
              && scanned < kScanCap; offset += sizeof(chunk)) {
         const DWORD64 remaining = region.RegionSize - offset;
         const std::size_t want = remaining < sizeof(chunk)
            ? static_cast<std::size_t>(remaining) : sizeof(chunk);
         SIZE_T got = 0;
         if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + offset), chunk, want, &got)
             || got < 8) continue;
         scanned += got;
         for (SIZE_T i = 0; i + 8 <= got; i += 8) {
            DWORD64 value = 0;
            std::memcpy(&value, chunk + i, 8);
            if (value != swapchain) continue;
            ++references;
            const DWORD64 holder = base + offset + i;
            bool identified = false;
            for (DWORD64 back = 0; back <= 0x800 && holder >= back; back += 0x10) {
               const DWORD64 candidate = holder - back;
               DWORD64 head = 0;
               SIZE_T headGot = 0;
               if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(candidate),
                      &head, sizeof(head), &headGot) || headGot != sizeof(head)) continue;
               // A vtable lives in a module image, and on x64 every module sits
               // in the 0x7ff... half, so this identifies a struct head without
               // enumerating modules.
               if (head < 0x7ff000000000ULL || head >= 0x800000000000ULL) continue;
               out[found].base = candidate;
               out[found].table = head;
               out[found].offset = back;
               log("MANUALMAP wrapper-ref holder=0x%llx base=0x%llx table=0x%llx offset=0x%llx game=0x%llx\n",
                  static_cast<unsigned long long>(holder),
                  static_cast<unsigned long long>(candidate),
                  static_cast<unsigned long long>(head), static_cast<unsigned long long>(back),
                  static_cast<unsigned long long>(gameBase));
               identified = true;
               ++found;
               break;
            }
            if (!identified)
               log("MANUALMAP wrapper-ref holder=0x%llx no-image-head\n",
                  static_cast<unsigned long long>(holder));
            if (found >= max) break;
         }
      }
      address = end > address ? end : address + 0x1000;
   }
   log("MANUALMAP wrapper-scan stats regions=%zu bytes=%llu refs=%zu game=0x%llx span=%llu\n",
      regions, static_cast<unsigned long long>(scanned), references,
      static_cast<unsigned long long>(gameBase), static_cast<unsigned long long>(gameSpan));
   if (scannedOut != nullptr) *scannedOut = scanned;
   return found;
}

#include <tlhelp32.h>

// Map an address in the target back to its module, so a candidate table can be
// named instead of guessed at from its numeric range.
struct ModuleRange {
   DWORD64 base;
   DWORD64 size;
   wchar_t name[64];
};

static std::size_t module_ranges(DWORD pid, ModuleRange *out, std::size_t max)
{
   if (out == nullptr || max == 0) return 0;
   Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid));
   if (!snapshot) return 0;
   MODULEENTRY32W entry{};
   entry.dwSize = sizeof(entry);
   if (!Module32FirstW(snapshot.get(), &entry)) return 0;
   std::size_t count = 0;
   do {
      if (count >= max) break;
      out[count].base = reinterpret_cast<DWORD64>(entry.modBaseAddr);
      out[count].size = static_cast<DWORD64>(entry.modBaseSize);
      wcsncpy_s(out[count].name, 64, entry.szModule, _TRUNCATE);
      ++count;
   } while (Module32NextW(snapshot.get(), &entry));
   return count;
}

static bool name_starts_with(const wchar_t *text, const wchar_t *prefix)
{
   while (*prefix != L'\0') {
      if (*text++ != *prefix++) return false;
   }
   return true;
}

static const wchar_t *module_of(const ModuleRange *ranges, std::size_t count,
   DWORD64 address, DWORD64 *offset)
{
   for (std::size_t i = 0; i < count; ++i) {
      if (address < ranges[i].base || address >= ranges[i].base + ranges[i].size) continue;
      if (offset) *offset = address - ranges[i].base;
      return ranges[i].name;
   }
   return L"?";
}

// Names an address even when the snapshot missed the module that owns it.  This
// client loads more modules than the table holds, so every frame past the cap
// read as ?+0x0 - the table's limit talking, not evidence.  VirtualQueryEx plus
// GetMappedFileName asks the loader directly and cannot overflow.
static const wchar_t *module_of_any(HANDLE process, const ModuleRange *ranges,
   std::size_t count, DWORD64 address, DWORD64 *offset)
{
   DWORD64 owned = 0;
   const wchar_t *named = module_of(ranges, count, address, &owned);
   if (named != nullptr && named[0] != L'?') {
      if (offset) *offset = owned;
      return named;
   }
   MEMORY_BASIC_INFORMATION info{};
   if (process != nullptr
       && VirtualQueryEx(process,
             reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(address)),
             &info, sizeof(info)) == sizeof(info)
       && info.Type == MEM_IMAGE && info.AllocationBase != nullptr) {
      wchar_t path[MAX_PATH]{};
      if (K32GetMappedFileNameW(process, info.AllocationBase, path, MAX_PATH) != 0) {
         const wchar_t *leaf = wcsrchr(path, L'\\');
         static wchar_t name[96]{};
         wcsncpy_s(name, 96, leaf != nullptr ? leaf + 1 : path, _TRUNCATE);
         if (offset) *offset = address - static_cast<DWORD64>(
            reinterpret_cast<std::uintptr_t>(info.AllocationBase));
         return name;
      }
   }
   if (offset) *offset = address;
   return L"?";
}

// Executable regions as they stand, so a block that is freed between the entry
// and the fault can be named by its size and allocation base instead of only
// being seen as the hole it left behind.
struct ExecRegion {
   std::uint64_t base;
   std::uint64_t size;
   DWORD protect;
   DWORD type;
};

static std::vector<ExecRegion> snapshot_exec_regions(HANDLE process)
{
   std::vector<ExecRegion> regions;
   if (process == nullptr) return regions;
   std::uint64_t cursor = 0x10000;
   for (std::size_t step = 0; step < 200000; ++step) {
      MEMORY_BASIC_INFORMATION info{};
      if (VirtualQueryEx(process,
             reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(cursor)),
             &info, sizeof(info)) != sizeof(info))
         break;
      const std::uint64_t base =
         static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(info.BaseAddress));
      const std::uint64_t size = static_cast<std::uint64_t>(info.RegionSize);
      if (size == 0) break;
      const DWORD access = info.Protect & 0xFF;
      const bool executable = access == PAGE_EXECUTE || access == PAGE_EXECUTE_READ
         || access == PAGE_EXECUTE_READWRITE || access == PAGE_EXECUTE_WRITECOPY;
      // Executable always, and every committed block big enough to be an arena:
      // the block the pointer names never executed itself, so an exec-only list
      // would watch it appear and vanish without ever holding it.
      if (info.State == MEM_COMMIT && (executable || size >= 0x1000000))
         regions.push_back({base, size, info.Protect, info.Type});
      cursor = base + size;
      if (cursor <= base) break;
      if (cursor >= 0x00007FFFFFFEFFFFull) break;
   }
   return regions;
}

// Where every thread of the target sits right now.  A client that stops
// responding has not faulted - it is parked - and the parked rip is the only
// thing that says on what.
static void log_thread_rips(HANDLE process, const wchar_t *when)
{
   if (process == nullptr) return;
   const DWORD pid = GetProcessId(process);
   std::vector<ModuleRange> ranges(512);
   const std::size_t moduleCount = module_ranges(pid, ranges.data(), ranges.size());
   Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0));
   if (!snapshot) return;
   THREADENTRY32 entry{};
   entry.dwSize = sizeof(entry);
   if (!Thread32First(snapshot.get(), &entry)) return;
   std::size_t shown = 0;
   do {
      if (entry.th32OwnerProcessID != pid) continue;
      Handle thread(OpenThread(THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE,
         entry.th32ThreadID));
      if (!thread) continue;
      CONTEXT context{};
      context.ContextFlags = CONTEXT_CONTROL;
      if (GetThreadContext(thread.get(), &context) == FALSE) continue;
      DWORD64 owned = 0;
      const wchar_t *owner = module_of_any(process, ranges.data(), moduleCount,
         static_cast<DWORD64>(context.Rip), &owned);
      log("MANUALMAP thread %ls tid=%lu rip=0x%llx %ls+0x%llx\n", when,
         static_cast<unsigned long>(entry.th32ThreadID),
         static_cast<unsigned long long>(context.Rip), owner,
         static_cast<unsigned long long>(owned));
      ++shown;
   } while (shown < 64 && Thread32Next(snapshot.get(), &entry));
}

// SizeOfImage of a module already mapped in the target.
static DWORD64 remote_image_size(HANDLE process, DWORD64 base, DWORD64 fallback)
{
   if (process == nullptr || base == 0) return fallback;
   std::uint8_t headers[0x400]{};
   SIZE_T got = 0;
   if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base), headers, sizeof(headers), &got)
       || got != sizeof(headers)) return fallback;
   const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(headers);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE
       || dos->e_lfanew <= 0
       || static_cast<std::size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > sizeof(headers))
      return fallback;
   const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(headers + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.SizeOfImage < 0x10000) return fallback;
   return nt->OptionalHeader.SizeOfImage;
}

// ── wrapper spy ───────────────────────────────────────────────────────────
// Swaps the game-side wrapper's table for a pass-through copy whose entries
// count calls and jump straight to the original method, so the render entry is
// identified by measurement instead of by a per-build offset.  Behaviour is
// unchanged: every stub tail-jumps to the slot it replaced.  The original
// pointer is restored before returning.
// mode 0: write the original pointer back (tests whether a write is detected)
// mode 1: point at a byte-identical copy (tests whether pointer identity is
//         checked)
// mode 2: point at pass-through stubs that count calls
static int wrapper_spy(HANDLE process, DWORD64 wrapper, DWORD64 table, int seconds, int mode)
{
   if (process == nullptr || wrapper == 0 || table == 0) return 1;
   if (mode == 0) {
      if (!write_remote(process, reinterpret_cast<void *>(static_cast<std::uintptr_t>(wrapper)),
             &table, sizeof(table))) {
         log("MANUALMAP spy noop-write-failed error=%lu\n", GetLastError());
         return 5;
      }
      log("MANUALMAP spy mode0 wrote-identity wrapper=0x%llx\n",
         static_cast<unsigned long long>(wrapper));
      for (int second = 0; second < seconds; ++second) {
         Sleep(1000);
         DWORD code = 0;
         if (!GetExitCodeProcess(process, &code) || code != STILL_ACTIVE) {
            log("MANUALMAP spy mode0 target-exited after %ds code=%lu\n", second + 1, code);
            return 0;
         }
      }
      log("MANUALMAP spy mode0 survived %ds\n", seconds);
      return 0;
   }
   constexpr std::size_t kSlots = 24;
   constexpr std::size_t kStubSize = 32;
   constexpr std::size_t kStubOffset = 0x1000;
   constexpr std::size_t kCounterOffset = 0x8000;
   auto *page = static_cast<std::uint8_t *>(VirtualAllocEx(process, nullptr, 0x10000,
      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
   if (page == nullptr) {
      log("MANUALMAP spy alloc-failed error=%lu\n", GetLastError());
      return 2;
   }
   const std::uint64_t tableAddress = reinterpret_cast<std::uint64_t>(page);
   const std::uint64_t stubBase = tableAddress + kStubOffset;
   const std::uint64_t counterBase = tableAddress + kCounterOffset;
   std::uint64_t entries[kSlots]{};
   std::uint8_t stubs[kSlots * kStubSize]{};
   for (std::size_t i = 0; i < kSlots; ++i) {
      if (mode == 1) {
         // Byte-identical copy: same entry points, different address.
         SIZE_T slotGot = 0;
         std::uint64_t original = 0;
         if (!ReadProcessMemory(process,
                reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(table + i * 8)),
                &original, sizeof(original), &slotGot) || slotGot != sizeof(original))
            original = 0;
         entries[i] = original;
         continue;
      }
      entries[i] = stubBase + i * kStubSize;
      const std::uint64_t counter = counterBase + i * 8;
      const std::uint64_t slot = table + i * 8;
      std::uint8_t *s = stubs + i * kStubSize;
      std::size_t at = 0;
      // mov r10, counter ; inc qword [r10]
      s[at++] = 0x49; s[at++] = 0xBA;
      std::memcpy(s + at, &counter, sizeof(counter)); at += sizeof(counter);
      s[at++] = 0x49; s[at++] = 0xFF; s[at++] = 0x02;
      // mov r10, slot ; jmp qword [r10]
      s[at++] = 0x49; s[at++] = 0xBA;
      std::memcpy(s + at, &slot, sizeof(slot)); at += sizeof(slot);
      s[at++] = 0x41; s[at++] = 0xFF; s[at++] = 0x22;
   }
   if (!write_remote(process, page, entries, sizeof(entries))
       || !write_remote(process, reinterpret_cast<void *>(static_cast<std::uintptr_t>(stubBase)),
             stubs, sizeof(stubs))
       || !protect_remote(process, page, 0x10000, PAGE_EXECUTE_READ)) {
      log("MANUALMAP spy write-failed error=%lu\n", GetLastError());
      return 3;
   }
   if (!write_remote(process, reinterpret_cast<void *>(static_cast<std::uintptr_t>(wrapper)),
          &tableAddress, sizeof(tableAddress))) {
      log("MANUALMAP spy swap-failed error=%lu\n", GetLastError());
      return 4;
   }
   log("MANUALMAP spy installed wrapper=0x%llx table=0x%llx copy=0x%llx\n",
      static_cast<unsigned long long>(wrapper),
      static_cast<unsigned long long>(table),
      static_cast<unsigned long long>(tableAddress));
   for (int second = 0; second < seconds; ++second) {
      Sleep(1000);
      std::uint64_t counts[kSlots]{};
      SIZE_T got = 0;
      if (!ReadProcessMemory(process,
             reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(counterBase)),
             counts, sizeof(counts), &got) || got != sizeof(counts)) {
         log("MANUALMAP spy read-failed at %ds error=%lu\n", second + 1, GetLastError());
         break;
      }
      char line[512]{};
      int used = std::snprintf(line, sizeof(line), "MANUALMAP spy t=%ds", second + 1);
      bool any = false;
      for (std::size_t i = 0; i < kSlots && used > 0
              && static_cast<std::size_t>(used) < sizeof(line); ++i) {
         if (counts[i] == 0) continue;
         any = true;
         used += std::snprintf(line + used, sizeof(line) - static_cast<std::size_t>(used),
            " s%zu=%llu", i, static_cast<unsigned long long>(counts[i]));
      }
      if (!any) std::snprintf(line + used, sizeof(line) - static_cast<std::size_t>(used), " no-calls");
      log("%s\n", line);
   }
   if (write_remote(process, reinterpret_cast<void *>(static_cast<std::uintptr_t>(wrapper)),
          &table, sizeof(table)))
      log("MANUALMAP spy restored\n");
   else
      log("MANUALMAP spy restore-failed error=%lu\n", GetLastError());
   return 0;
}

// Installs the counting pass-through on every candidate at once, so one run
// says which object the renderer actually calls through.  Nothing is
// intercepted: each stub bumps its own counter and jumps to the original.
static int context_spy_all(HANDLE process, const DWORD64 *objects, std::size_t count,
   int seconds)
{
   if (process == nullptr || objects == nullptr || count == 0) return 1;
   constexpr std::size_t kSlots = 24;
   constexpr std::size_t kStubSize = 32;
   constexpr std::size_t kStubOffset = 0x1000;
   constexpr std::size_t kCounterOffset = 0x8000;
   struct Installed {
      DWORD64 object;
      DWORD64 table;
      std::uint64_t page;
   };
   Installed live[8]{};
   std::size_t installed = 0;
   for (std::size_t index = 0; index < count && installed < 8; ++index) {
      DWORD64 table = 0;
      SIZE_T got = 0;
      if (!ReadProcessMemory(process,
             reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(objects[index])),
             &table, sizeof(table), &got) || got != sizeof(table) || table == 0) continue;
      auto *page = static_cast<std::uint8_t *>(VirtualAllocEx(process, nullptr, 0x10000,
         MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
      if (page == nullptr) break;
      const std::uint64_t tableAddress = reinterpret_cast<std::uint64_t>(page);
      const std::uint64_t stubBase = tableAddress + kStubOffset;
      const std::uint64_t counterBase = tableAddress + kCounterOffset;
      std::uint64_t entries[kSlots]{};
      std::uint8_t stubs[kSlots * kStubSize]{};
      for (std::size_t i = 0; i < kSlots; ++i) {
         entries[i] = stubBase + i * kStubSize;
         const std::uint64_t counter = counterBase + i * 8;
         const std::uint64_t slot = table + i * 8;
         std::uint8_t *s = stubs + i * kStubSize;
         std::size_t at = 0;
         s[at++] = 0x49; s[at++] = 0xBA;
         std::memcpy(s + at, &counter, sizeof(counter)); at += sizeof(counter);
         s[at++] = 0x49; s[at++] = 0xFF; s[at++] = 0x02;
         s[at++] = 0x49; s[at++] = 0xBA;
         std::memcpy(s + at, &slot, sizeof(slot)); at += sizeof(slot);
         s[at++] = 0x41; s[at++] = 0xFF; s[at++] = 0x22;
      }
      if (!write_remote(process, page, entries, sizeof(entries))
          || !write_remote(process, reinterpret_cast<void *>(static_cast<std::uintptr_t>(stubBase)),
                stubs, sizeof(stubs))
          || !protect_remote(process, page, 0x10000, PAGE_EXECUTE_READ)
          || !write_remote(process,
                reinterpret_cast<void *>(static_cast<std::uintptr_t>(objects[index])),
                &tableAddress, sizeof(tableAddress))) {
         log("MANUALMAP ctx spy[%zu] failed error=%lu\n", index, GetLastError());
         continue;
      }
      live[installed].object = objects[index];
      live[installed].table = table;
      live[installed].page = tableAddress;
      log("MANUALMAP ctx spy[%zu] object=0x%llx table=0x%llx copy=0x%llx\n", installed,
         static_cast<unsigned long long>(objects[index]),
         static_cast<unsigned long long>(table),
         static_cast<unsigned long long>(tableAddress));
      ++installed;
   }
   log("MANUALMAP ctx spy installed=%zu of %zu\n", installed, count);
   for (int second = 0; second < seconds; ++second) {
      Sleep(1000);
      for (std::size_t index = 0; index < installed; ++index) {
         std::uint64_t counts[kSlots]{};
         SIZE_T got = 0;
         if (!ReadProcessMemory(process,
                reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(live[index].page + kCounterOffset)),
                counts, sizeof(counts), &got) || got != sizeof(counts)) {
            log("MANUALMAP ctx spy read-failed obj=%zu at %ds error=%lu\n", index, second + 1,
               GetLastError());
            return 0;
         }
         bool any = false;
         for (std::size_t i = 0; i < kSlots; ++i) if (counts[i] != 0) { any = true; break; }
         if (!any) continue;
         char line[512]{};
         int used = std::snprintf(line, sizeof(line), "MANUALMAP ctx calls t=%ds obj=%zu",
            second + 1, index);
         for (std::size_t i = 0; i < kSlots && used > 0
                 && static_cast<std::size_t>(used) < sizeof(line); ++i) {
            if (counts[i] == 0) continue;
            used += std::snprintf(line + used, sizeof(line) - static_cast<std::size_t>(used),
               " s%zu=%llu", i, static_cast<unsigned long long>(counts[i]));
         }
         log("%s\n", line);
      }
   }
   for (std::size_t index = 0; index < installed; ++index) {
      if (!write_remote(process,
             reinterpret_cast<void *>(static_cast<std::uintptr_t>(live[index].object)),
             &live[index].table, sizeof(live[index].table)))
         log("MANUALMAP ctx restore-failed obj=%zu error=%lu\n", index, GetLastError());
   }
   log("MANUALMAP ctx spy restored=%zu\n", installed);
   return 0;
}

// The kit ships PrismShade's dxgi.dll beside injector.exe, so this process's own
// dxgi is the proxy, not the system module.  A Present offset measured here
// therefore lands inside PrismShade and past the end of the client's image, where
// MinHook correctly refuses it as not executable.  A live swapchain object in
// the target points at the real table, and its slot 8 begins with dxgi's
// Present prologue, which is exactly what the scanner matches, so the address
// comes from the build the client actually runs.
static std::size_t scan_context_objects(HANDLE process, DWORD64 d3d11Base, DWORD64 span,
   DWORD64 omSlot, DWORD64 clearSlot, DWORD64 *out, std::size_t max)
{
   if (process == nullptr || d3d11Base == 0 || clearSlot == 0 || out == nullptr) return 0;
   std::size_t found = 0;
   const DWORD64 end = d3d11Base + span;
   static unsigned char chunk[1 << 20];
   SYSTEM_INFO system{};
   GetSystemInfo(&system);
   DWORD64 address = reinterpret_cast<DWORD64>(system.lpMinimumApplicationAddress);
   const DWORD64 ceiling = reinterpret_cast<DWORD64>(system.lpMaximumApplicationAddress);
   std::size_t scanned = 0;
   while (address < ceiling && scanned < 12ull * 1024ull * 1024ull * 1024ull) {
      MEMORY_BASIC_INFORMATION region{};
      if (VirtualQueryEx(process, reinterpret_cast<LPCVOID>(address), &region, sizeof(region))
          != sizeof(region)) break;
      const DWORD64 base = reinterpret_cast<DWORD64>(region.BaseAddress);
      const DWORD64 regionEnd = base + region.RegionSize;
      const bool readable = region.State == MEM_COMMIT
         && (region.Type == MEM_PRIVATE || region.Type == MEM_MAPPED)
         && (region.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY
             | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0
         && (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0;
      if (!readable) { address = regionEnd > address ? regionEnd : address + 0x1000; continue; }
      for (DWORD64 offset = 0; offset < region.RegionSize; offset += sizeof(chunk)) {
         const DWORD64 remaining = region.RegionSize - offset;
         const SIZE_T want = remaining < sizeof(chunk)
            ? static_cast<SIZE_T>(remaining) : sizeof(chunk);
         SIZE_T got = 0;
         if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + offset), chunk,
                want, &got) || got < 8) continue;
         scanned += got;
         for (SIZE_T i = 0; i + 8 <= got; i += 8) {
            DWORD64 table = 0;
            std::memcpy(&table, chunk + i, 8);
            if (table < d3d11Base || table >= end) continue;
            DWORD64 entries[64]{};
            SIZE_T read = 0;
            if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(table), entries,
                   sizeof(entries), &read) || read < sizeof(entries)) continue;
            // Any table whose Draw and Clear both land in d3d11 is a context table
            // for some device flavour; the exact function addresses differ between
            // them, so the module range is the test and not an equality.
            if (entries[53] < d3d11Base || entries[53] >= end) continue;
            if (entries[13] < d3d11Base || entries[13] >= end) continue;
            if (omSlot != 0 && entries[13] != omSlot) continue;
            // A table that merely *contains* d3d11 pointers is not a context: only
            // the one whose clear slot is the entry the build resolves is.  Without
            // this, a wide scan repoints dozens of unrelated objects.
            if (clearSlot != 0 && entries[53] != clearSlot) continue;
            log("MANUALMAP context-object 0x%llx table=0x%llx clear=0x%llx\n",
               static_cast<unsigned long long>(base + offset + i),
               static_cast<unsigned long long>(table),
               static_cast<unsigned long long>(entries[53]));
            out[found++] = base + offset + i;
            if (found >= max) return found;
            continue;
         }
      }
      address = regionEnd > address ? regionEnd : address + 0x1000;
   }
   return found;
}

static DWORD64 discover_remote_present(HANDLE process, DWORD pid, DWORD64 *swapchain,
   std::size_t *scannedOut = nullptr)
{
   if (swapchain) *swapchain = 0;
   if (scannedOut != nullptr) *scannedOut = 0;
   if (process == nullptr) return 0;
   const std::uintptr_t dxgiBase = remote_module_base(pid, L"dxgi.dll");
   if (dxgiBase == 0) return 0;
   const DWORD64 span = remote_image_size(process, dxgiBase, 0x200000);
   // The hard-coded prologue only matches the Windows build it was written on.
   // Measure this machine's Present once and read the same RVA out of the
   // target's dxgi before scanning, so mapdisguised/patchom do not spin through
   // every readable region with a signature that can never match.
   if (!g_presentHeadMeasured) {
      const DWORD64 presentRva = probe_local_present_rva();
      if (presentRva != 0 && presentRva + sizeof(g_presentHead) <= span) {
         unsigned char head[sizeof(g_presentHead)]{};
         SIZE_T got = 0;
         if (ReadProcessMemory(process, reinterpret_cast<LPCVOID>(dxgiBase + presentRva),
                head, sizeof(head), &got) && got == sizeof(head)) {
            set_present_signature(head);
         }
      }
   }
   DWORD64 objects[8]{};
   DWORD64 slots[8]{};
   DWORD64 refs[8]{};
   const std::size_t hits = scan_swapchain_candidates(process, dxgiBase, span, 0,
      objects, slots, refs, 8, scannedOut);
   if (hits == 0) {
      DWORD64 object = 0;
      const DWORD64 present = discover_copied_swapchain(process, dxgiBase, span, &object);
      if (present != 0 && object != 0) {
         if (swapchain) *swapchain = object;
         log("MANUALMAP present-discovered slot=0x%llx offset=0x0 swapchain=0x%llx ref=0\n",
            static_cast<unsigned long long>(present),
            static_cast<unsigned long long>(object));
         return present;
      }
   }
   std::size_t best = hits;
   DWORD64 bestRef = 0;
   for (std::size_t i = 0; i < hits; ++i) {
      if (slots[i] < dxgiBase || slots[i] >= dxgiBase + span) continue;
      if (refs[i] >= bestRef) { bestRef = refs[i]; best = i; }
   }
   if (best >= hits) return 0;
   if (swapchain) *swapchain = objects[best];
   log("MANUALMAP present-discovered slot=0x%llx offset=0x%llx swapchain=0x%llx ref=%llu\n",
      static_cast<unsigned long long>(slots[best]),
      static_cast<unsigned long long>(slots[best] - dxgiBase),
      static_cast<unsigned long long>(objects[best]),
      static_cast<unsigned long long>(bestRef));
   return slots[best];
}


bool resolve_remote_hook_targets(DWORD pid, DWORD64 out[5])

{
   // The kit ships PrismShade's dxgi.dll next to injector.exe, and the loader
   // searches the application directory before System32.  A probe built without
   // this step takes its swapchain vtable from PrismShade, so every translated RVA
   // is a PrismShade offset and the build-stamp check rejects all five targets.
   // Loading System32's dxgi by absolute path first makes it the module d3d11
   // binds to, so the probe measures the build the client actually runs.
   wchar_t systemDirectory[MAX_PATH]{};
   const UINT systemLength = GetSystemDirectoryW(systemDirectory, MAX_PATH);
   if (systemLength != 0 && systemLength + 12 < MAX_PATH) {
      wcscat_s(systemDirectory, L"\\dxgi.dll");
      LoadLibraryExW(systemDirectory, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
   }
   const HMODULE d3d11 = LoadLibraryW(PS_OBF_WIDE("d3d11.dll").c_str());
   if (!d3d11) return false;
   const auto create = reinterpret_cast<D3D11CreateDeviceAndSwapChain_t>(
      GetProcAddress(d3d11, PS_OBF("D3D11CreateDeviceAndSwapChain").c_str()));
   if (!create) {
      FreeLibrary(d3d11);
      return false;
   }

   const HINSTANCE instance = GetModuleHandleW(nullptr);
   const wchar_t *className = L"PrismShadeHookProbe";
   WNDCLASSW windowClass{};
   windowClass.lpfnWndProc = DefWindowProcW;
   windowClass.hInstance = instance;
   windowClass.lpszClassName = className;
   RegisterClassW(&windowClass);

   bool resolved = false;
   // Index 0 of the probe's table is Present; kept so its bytes can be compared
   // with the target's before the derived address is trusted.
   void *probePresent = nullptr;
   // True when Present was read out of the target's own vtable rather than
   // translated from a probe RVA; the build-stamp gate below only guards the
   // latter, and the target's proxy dxgi never matches the system file.
   bool presentFromTargetChain = false;
   HWND window = CreateWindowW(className, L"", WS_OVERLAPPED, 0, 0, 32, 32,
      nullptr, nullptr, instance, nullptr);
   if (window) {
      DXGI_SWAP_CHAIN_DESC description{};
      description.BufferCount = 1;
      description.BufferDesc.Width = 32;
      description.BufferDesc.Height = 32;
      description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
      description.OutputWindow = window;
      description.SampleDesc.Count = 1;
      description.Windowed = TRUE;

      Microsoft::WRL::ComPtr<ID3D11Device> device;
      Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
      Microsoft::WRL::ComPtr<IDXGISwapChain> swap;
      HRESULT created = create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
         D3D11_SDK_VERSION, &description, swap.GetAddressOf(), device.GetAddressOf(), nullptr,
         context.GetAddressOf());
      if (FAILED(created)) {
         created = create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &description, swap.GetAddressOf(), device.GetAddressOf(), nullptr,
            context.GetAddressOf());
      }
      if (SUCCEEDED(created) && swap && context) {
         auto **swapTable = *reinterpret_cast<void ***>(swap.Get());
         auto **contextTable = *reinterpret_cast<void ***>(context.Get());
         // Slot 8 of the probe's table is the system dxgi Present this machine
         // runs; the client's forwarding proxy ends up in the same function.
         set_present_signature(swapTable[8]);
         // Same member order as the runtime probe, taken from the SDK vtbls.
         void *local[5] = {swapTable[8], contextTable[13], contextTable[12],
            contextTable[21], contextTable[20]};
         resolved = true;
         probePresent = local[0];
         for (int i = 0; i < 5 && resolved; ++i) {
            HMODULE owner = owning_module(local[i]);
            if (!owner) {
               resolved = false;
               break;
            }
            wchar_t path[MAX_PATH]{};
            if (!GetModuleFileNameW(owner, path, MAX_PATH)) {
               resolved = false;
               break;
            }
            const wchar_t *file = wcsrchr(path, L'\\');
            file = file ? file + 1 : path;
            const std::uintptr_t remoteBase = remote_module_base(pid, file);
            if (!remoteBase) {
               resolved = false;
               break;
            }
            const std::uintptr_t offset = reinterpret_cast<std::uintptr_t>(local[i])
               - reinterpret_cast<std::uintptr_t>(owner);
            out[i] = static_cast<DWORD64>(remoteBase + offset);
            std::fprintf(stderr, "DEBUG hook[%d] local=%p owner=%ls remoteBase=%p addr=%p\n",
               i, local[i], file, reinterpret_cast<void *>(remoteBase),
               reinterpret_cast<void *>(static_cast<std::uintptr_t>(out[i])));
         }
      }
   }
   // Present is taken from the target, never from the local probe: the probe's
   // swapchain belongs to PrismShade when the kit's dxgi shadows System32, and a
   // rebased PrismShade offset is not a valid system-dxgi address.
   // Present's address is already derived above by rebasing the probe's slot 8
   // onto the target's own dxgi.  That derivation is only trusted when the
   // target serves the same sixteen bytes - the same module build, same
   // function - which is exactly the condition the swapchain scan used to
   // establish.  Discovering it from a swapchain instead needs a swapchain,
   // and finding the swapchain needs Present, so the derived address has to be
   // accepted first or neither route ever completes.
   if (resolved) {
      bool derivedIsSame = false;
      if (probePresent != nullptr) {
         Handle reader(OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION,
            FALSE, pid));
         std::uint64_t localHead[2]{};
         std::memcpy(localHead, probePresent, sizeof(localHead));
         std::uint64_t remoteHead[2]{};
         SIZE_T headGot = 0;
         if (reader && ReadProcessMemory(reader.get(),
                reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(out[0])), remoteHead,
                sizeof(remoteHead), &headGot) && headGot == sizeof(remoteHead)
             && remoteHead[0] == localHead[0] && remoteHead[1] == localHead[1]) {
            derivedIsSame = true;
            log("MANUALMAP present-derived 0x%llx build-match=1\n",
               static_cast<unsigned long long>(out[0]));
         } else {
            log("MANUALMAP present-derived 0x%llx build-match=0\n",
               static_cast<unsigned long long>(out[0]));
         }
      }
      if (!derivedIsSame) {
         Handle reader(OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
         DWORD64 vtableSwapchain = 0;
         DWORD64 fromVtable = 0;
         const std::uintptr_t remoteDxgi = remote_module_base(pid, L"dxgi.dll");
         if (reader && remoteDxgi != 0) {
            const DWORD64 remoteSpan = remote_image_size(reader.get(), remoteDxgi, 0x1000000);
            fromVtable = discover_present_from_vtable(reader.get(), remoteDxgi, remoteSpan,
               &vtableSwapchain);
         }
         if (fromVtable != 0) {
            out[0] = fromVtable;
            presentFromTargetChain = true;
            g_chainObject = vtableSwapchain;
            log("MANUALMAP present-from-vtable 0x%llx swapchain=0x%llx\n",
               static_cast<unsigned long long>(fromVtable),
               static_cast<unsigned long long>(vtableSwapchain));
         } else {
            DWORD64 discoveredSwapchain = 0;
            const DWORD64 discovered = reader
               ? discover_remote_present(reader.get(), pid, &discoveredSwapchain) : 0;
            if (discovered != 0) {
               out[0] = discovered;
            } else {
               resolved = false;
               log("MANUALMAP present-unresolved\n");
            }
         }
      }
   }
   if (resolved) {
      // A hook is only correct if the target maps the same build of the module
      // we probed, so read its Present bytes back and print them.
      std::uint8_t remoteHead[16]{};
      SIZE_T got = 0;
      Handle reader(OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
      if (reader && ReadProcessMemory(reader.get(),
             reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(out[0])), remoteHead,
             sizeof(remoteHead), &got) && got == sizeof(remoteHead)) {
         log("MANUALMAP present-head %02x %02x %02x %02x %02x %02x %02x %02x\n",
            remoteHead[0], remoteHead[1], remoteHead[2], remoteHead[3],
            remoteHead[4], remoteHead[5], remoteHead[6], remoteHead[7]);
      } else {
         log("MANUALMAP present-head read-failed error=%lu\n", GetLastError());
      }
   }
   if (resolved) {
      // Same-named modules can still be different builds; compare the remote
      // PE identity against ours before trusting a translated RVA.
      Handle reader(OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
      const std::uintptr_t remoteDxgi = remote_module_base(pid, L"dxgi.dll");
      std::uint8_t remotePe[0x400]{};
      SIZE_T got = 0;
      if (reader && remoteDxgi && ReadProcessMemory(reader.get(),
             reinterpret_cast<LPCVOID>(remoteDxgi), remotePe, sizeof(remotePe), &got)
          && got == sizeof(remotePe)) {
         const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(remotePe);
         const auto *remoteNt = (dos->e_lfanew > 0
            && static_cast<std::size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) <= sizeof(remotePe))
            ? reinterpret_cast<const IMAGE_NT_HEADERS64 *>(remotePe + dos->e_lfanew) : nullptr;
         unsigned long remoteStamp = 0, localStamp = 0, remoteSize = 0, localSize = 0;
         if (remoteNt && remoteNt->Signature == IMAGE_NT_SIGNATURE) {
            remoteStamp = remoteNt->FileHeader.TimeDateStamp;
            remoteSize = remoteNt->OptionalHeader.SizeOfImage;
         }
         // The injector runs from the kit folder, which ships the PrismShade
         // proxy under the name dxgi.dll; GetModuleHandleW would describe that
         // proxy rather than the module the client maps.  The target loads
         // System32\dxgi.dll, so that file is the build to compare against.
         {
            wchar_t systemPath[MAX_PATH]{};
            const UINT systemPathLength = GetSystemDirectoryW(systemPath, MAX_PATH);
            if (systemPathLength > 0 && systemPathLength + 12 < MAX_PATH) {
               wcscat_s(systemPath, L"\\dxgi.dll");
               Handle systemFile(CreateFileW(systemPath, GENERIC_READ, FILE_SHARE_READ, nullptr,
                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
               std::uint8_t headers[0x400]{};
               DWORD headerBytes = 0;
               if (systemFile && ReadFile(systemFile.get(), headers, sizeof(headers),
                      &headerBytes, nullptr) && headerBytes > 0x200) {
                  const auto *systemDos = reinterpret_cast<const IMAGE_DOS_HEADER *>(headers);
                  const auto *systemNt = (systemDos->e_lfanew > 0
                     && static_cast<std::size_t>(systemDos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64)
                        <= sizeof(headers))
                     ? reinterpret_cast<const IMAGE_NT_HEADERS64 *>(
                        headers + systemDos->e_lfanew)
                     : nullptr;
                  if (systemNt && systemNt->Signature == IMAGE_NT_SIGNATURE) {
                     localStamp = systemNt->FileHeader.TimeDateStamp;
                     localSize = systemNt->OptionalHeader.SizeOfImage;
                  }
               }
            }
         }
         log("MANUALMAP dxgi-build remote-stamp=%08lx remote-size=%lu local-stamp=%08lx local-size=%lu present-rva=0x%llx\n",

            remoteStamp, remoteSize, localStamp, localSize,
            static_cast<unsigned long long>(static_cast<std::uintptr_t>(out[0]) - remoteDxgi));
         if (remoteStamp != localStamp && !presentFromTargetChain) {
            resolved = false;
            log("MANUALMAP hook-targets rejected build-mismatch\n");
         } else if (remoteStamp != localStamp) {
            log("MANUALMAP build-mismatch ignored, present came from the target chain\n");
         }
      }
   }
   if (window) DestroyWindow(window);
   UnregisterClassW(className, instance);
   FreeLibrary(d3d11);
   return resolved;
}

// ── offset dump / load ────────────────────────────────────────────────────

std::string hex_value(std::uint64_t value)
{
   char text[32]{};
   std::snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(value));
   return std::string(text);
}

bool write_text_file(const std::filesystem::path &path, const std::string &text)
{
   std::ofstream stream(path, std::ios::binary | std::ios::trunc);
   if (!stream) return false;
   stream.write(text.data(), static_cast<std::streamsize>(text.size()));
   stream.flush();
   return stream.good();
}

// PE identity of an image already mapped in the target.
bool image_identity(HANDLE process, DWORD64 base, std::uint32_t *stamp,
   std::uint32_t *imageSize)
{
   if (process == nullptr || base == 0) return false;
   std::uint8_t headers[0x400]{};
   SIZE_T got = 0;
   if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(base)),
          headers, sizeof(headers), &got) || got != sizeof(headers)) return false;
   const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(headers);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE
       || dos->e_lfanew <= 0
       || static_cast<std::size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > sizeof(headers))
      return false;
   const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(headers + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
   if (stamp != nullptr) *stamp = nt->FileHeader.TimeDateStamp;
   if (imageSize != nullptr) *imageSize = nt->OptionalHeader.SizeOfImage;
   return true;
}

// The client's own executable, not the runtime DLL that shares its prefix.
const ModuleRange *client_range(const ModuleRange *ranges, std::size_t count)
{
   const ModuleRange *client = nullptr;
   for (std::size_t index = 0; index < count; ++index) {
      if (!name_starts_with(ranges[index].name, L"RobloxPlayerBeta")) continue;
      const std::size_t length = std::wcslen(ranges[index].name);
      const bool executable = length > 4
         && std::wcsncmp(ranges[index].name + length - 4, L".exe", 4) == 0;
      if (client == nullptr || executable) client = &ranges[index];
      if (executable) break;
   }
   return client;
}

const ModuleRange *named_range(const ModuleRange *ranges, std::size_t count, const wchar_t *name)
{
   const std::size_t length = std::wcslen(name);
   for (std::size_t index = 0; index < count; ++index) {
      if (std::wcslen(ranges[index].name) == length
          && std::wcsncmp(ranges[index].name, name, length) == 0)
         return &ranges[index];
   }
   return nullptr;
}

// The slot fields are written as plain decimal numbers, so they are read the
// same way: parsing "53" as hex turned it into 83 on every reload.
bool json_dec(const std::string &text, const char *key, std::uint64_t *out)
{
   const std::size_t at = text.find(key);
   if (at == std::string::npos || out == nullptr) return false;
   std::size_t cursor = at + std::strlen(key);
   while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == ':'
             || text[cursor] == '"'))
      ++cursor;
   char *end = nullptr;
   const unsigned long long value = std::strtoull(text.c_str() + cursor, &end, 10);
   if (end == text.c_str() + cursor) return false;
   *out = value;
   return true;
}

bool json_hex(const std::string &text, const char *key, std::uint64_t *out)
{
   const std::size_t at = text.find(key);
   if (at == std::string::npos || out == nullptr) return false;
   std::size_t cursor = at + std::strlen(key);
   while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == ':'
             || text[cursor] == '"'))
      ++cursor;
   char *end = nullptr;
   const unsigned long long value = std::strtoull(text.c_str() + cursor, &end, 16);
   if (end == text.c_str() + cursor) return false;
   *out = value;
   return true;
}

} // namespace

// The private-file primitives above, shared with the other loader translation
// units.  They have no header of their own: the loaders are one program.
bool write_handoff_record(const std::filesystem::path &path, const void *data, std::size_t size)
{
   return write_private_file(path, data, size);
}

bool read_handoff_record(const std::filesystem::path &path, std::string &text)
{
   return read_private_file(path, text);
}

namespace {

// The measured-camera validation the stub uses, duplicated here so the dumper
// can identify the VisualEngine global without trusting a stale RVA.  The
// matrix is world-to-clip; the same strict checks reject random pointers.
bool camera_dump_finite(float value) { return std::isfinite(value); }

float camera_dump_dot(const float a[3], const float b[3])
{
   return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

float camera_dump_det(const float a[3], const float b[3], const float c[3])
{
   return a[0] * (b[1] * c[2] - b[2] * c[1])
      - a[1] * (b[0] * c[2] - b[2] * c[0])
      + a[2] * (b[0] * c[1] - b[1] * c[0]);
}

bool camera_dump_extract(const float m[16], float *fov_out)
{
   for (int i = 0; i < 16; ++i) {
      if (!camera_dump_finite(m[i])) return false;
   }
   const float row0[3] = {m[0], m[1], m[2]};
   const float row1[3] = {m[4], m[5], m[6]};
   const float row3[3] = {m[12], m[13], m[14]};
   const float len0 = std::sqrt(camera_dump_dot(row0, row0));
   const float len1 = std::sqrt(camera_dump_dot(row1, row1));
   const float len3 = std::sqrt(camera_dump_dot(row3, row3));
   if (!(len0 > 0.01f && len0 < 1000.0f)) return false;
   if (!(len1 > 0.01f && len1 < 1000.0f)) return false;
   if (!(len3 > 0.98f && len3 < 1.02f)) return false;
   float axis0[3], axis1[3], axis2[3];
   for (int i = 0; i < 3; ++i) {
      axis0[i] = row0[i] / len0;
      axis1[i] = row1[i] / len1;
   }
   const float sign = camera_dump_det(axis0, axis1, row3) >= 0.0f ? 1.0f : -1.0f;
   for (int i = 0; i < 3; ++i) axis2[i] = sign * row3[i] / len3;
   if (!(camera_dump_det(axis0, axis1, axis2) > 0.95f)) return false;
   const float t0 = m[3] / len0;
   const float t1 = m[7] / len1;
   const float t2 = sign * m[15] / len3;
   float position[3];
   for (int i = 0; i < 3; ++i) {
      position[i] = -(t0 * axis0[i] + t1 * axis1[i] + t2 * axis2[i]);
      if (!camera_dump_finite(position[i]) || position[i] < -1.0e7f || position[i] > 1.0e7f)
         return false;
   }
   const float aspect = len1 / len0;
   if (!(aspect > 0.05f && aspect < 20.0f)) return false;
   const float fov = 2.0f * std::atan(1.0f / len1);
   const float fovDegrees = fov * 57.2957795f;
   if (!(fovDegrees > 5.0f && fovDegrees < 175.0f)) return false;
   const float p22 = m[8] * axis2[0] + m[9] * axis2[1] + m[10] * axis2[2];
   const float p23 = m[11] - p22 * t2;
   const float nearCandidates[2] = {
      sign < 0.0f ? p23 / p22 : -p23 / p22,
      sign < 0.0f ? p23 / (1.0f + p22) : p23 / (1.0f - p22)
   };
   int nearMatches = 0;
   for (int i = 0; i < 2; ++i) {
      if (nearCandidates[i] > 0.0005f && nearCandidates[i] < 10.0f) ++nearMatches;
   }
   if (nearMatches != 1) return false;
   const float forward[3] = {sign * axis2[0], sign * axis2[1], sign * axis2[2]};
   const float probe[3] = {position[0] + forward[0] * 10.0f,
      position[1] + forward[1] * 10.0f, position[2] + forward[2] * 10.0f};
   const float w = m[12] * probe[0] + m[13] * probe[1] + m[14] * probe[2] + m[15];
   const float x = m[0] * probe[0] + m[1] * probe[1] + m[2] * probe[2] + m[3];
   const float y = m[4] * probe[0] + m[5] * probe[1] + m[6] * probe[2] + m[7];
   if (!(w > 9.0f && w < 11.0f)) return false;
   if (!(x / w > -0.2f && x / w < 0.2f)) return false;
   if (!(y / w > -0.2f && y / w < 0.2f)) return false;
   if (fov_out != nullptr) *fov_out = fovDegrees;
   return true;
}

// Scans the client's writable image sections for a pointer whose object starts
// with an in-image vtable and whose camera matrix passes the camera check.  The
// known 0x1b0 offset is tried first; when it no longer validates, a bounded
// scan of the object body finds the moved offset so a client update cannot
// leave the dump carrying the old layout.
bool discover_visual_engine_rva(HANDLE process, const ModuleRange &client,
   std::uint64_t *rva_out, std::uint64_t *view_matrix_out)
{
   if (rva_out == nullptr) return false;
   IMAGE_DOS_HEADER dos{};
   if (!read_remote(process, reinterpret_cast<const void *>(client.base), &dos, sizeof(dos))
       || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0 || dos.e_lfanew > 0x1000)
      return false;
   IMAGE_NT_HEADERS64 nt{};
   if (!read_remote(process, reinterpret_cast<const void *>(client.base + dos.e_lfanew),
          &nt, sizeof(nt))
       || nt.Signature != IMAGE_NT_SIGNATURE
       || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
      return false;
   const std::uint64_t imageEnd = client.base + nt.OptionalHeader.SizeOfImage;
   const WORD sectionCount = nt.FileHeader.NumberOfSections;
   if (sectionCount == 0 || sectionCount > 96) return false;
   std::vector<IMAGE_SECTION_HEADER> sections(sectionCount);
   if (!read_remote(process,
          reinterpret_cast<const void *>(client.base + dos.e_lfanew + sizeof(IMAGE_NT_HEADERS64)),
          sections.data(), sections.size() * sizeof(IMAGE_SECTION_HEADER)))
      return false;
   constexpr std::size_t kChunkBytes = 1u << 20;
   std::vector<std::uint8_t> chunk(kChunkBytes);
   auto scan_candidates = [&](auto &&visit) -> bool {
      for (const IMAGE_SECTION_HEADER &section : sections) {
         if ((section.Characteristics & IMAGE_SCN_MEM_WRITE) == 0
             || (section.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0) continue;
         const std::uint64_t size = section.Misc.VirtualSize;
         if (size < 8 || size > 64ull * 1024ull * 1024ull) continue;
         const std::uint64_t start = client.base + section.VirtualAddress;
         const std::uint64_t end = start + size;
         for (std::uint64_t chunkStart = start; chunkStart < end; chunkStart += kChunkBytes) {
            const std::size_t want = static_cast<std::size_t>(
               std::min<std::uint64_t>(kChunkBytes, end - chunkStart));
            if (!read_remote(process, reinterpret_cast<const void *>(chunkStart),
                   chunk.data(), want)) continue;
            for (std::size_t offset = 0; offset + 8 <= want; offset += 8) {
               std::uint64_t candidate = 0;
               std::memcpy(&candidate, chunk.data() + offset, sizeof(candidate));
               if (candidate < 0x10000 || candidate >= 0x00007FFFFFFFFFFFULL
                   || (candidate & 7) != 0) continue;
               std::uint64_t vtable = 0;
               if (!read_remote(process, reinterpret_cast<const void *>(candidate),
                      &vtable, sizeof(vtable))) continue;
               if (vtable < client.base || vtable >= imageEnd) continue;
               if (visit(candidate, chunkStart + offset - client.base)) return true;
            }
         }
      }
      return false;
   };

   std::uint64_t hitRva = 0, hitPtr = 0;
   float hitFov = 0.0f;
   if (scan_candidates([&](std::uint64_t candidate, std::uint64_t slotRva) {
          float matrix[16]{};
          if (!read_remote(process,
                 reinterpret_cast<const void *>(candidate + 0x1b0), matrix, sizeof(matrix)))
             return false;
          if (!camera_dump_extract(matrix, &hitFov)) return false;
          hitRva = slotRva;
          hitPtr = candidate;
          return true;
       })) {
      *rva_out = hitRva;
      if (view_matrix_out != nullptr) *view_matrix_out = 0x1b0;
      log("MANUALMAP dump visual-engine rva=0x%llx ptr=0x%llx fov=%.2f view-matrix=0x1b0\n",
         static_cast<unsigned long long>(*rva_out),
         static_cast<unsigned long long>(hitPtr), hitFov);
      return true;
   }

   struct WideHit {
      std::uint64_t slotRva;
      std::uint64_t ptr;
      std::uint64_t offset;
      float fov;
   };
   WideHit hits[4]{};
   int hitCount = 0;
   bool overflow = false;
   scan_candidates([&](std::uint64_t candidate, std::uint64_t slotRva) {
      std::uint8_t object[0x400]{};
      if (!read_remote(process, reinterpret_cast<const void *>(candidate),
             object, sizeof(object)))
         return false;
      for (std::uint64_t at = 0x10; at + sizeof(float) * 16 <= sizeof(object); at += 8) {
         float matrix[16]{};
         std::memcpy(matrix, object + at, sizeof(matrix));
         float fov = 0.0f;
         if (!camera_dump_extract(matrix, &fov)) continue;
         bool duplicate = false;
         for (int i = 0; i < hitCount && i < 4; ++i) {
            if (hits[i].offset == at && hits[i].slotRva == slotRva) {
               duplicate = true;
               break;
            }
         }
         if (duplicate) continue;
         if (hitCount < 4) {
            hits[hitCount++] = WideHit{slotRva, candidate, at, fov};
         } else {
            overflow = true;
            return true;
         }
      }
      return false;
   });
   if (hitCount == 1 && !overflow) {
      *rva_out = hits[0].slotRva;
      if (view_matrix_out != nullptr) *view_matrix_out = hits[0].offset;
      log("MANUALMAP dump visual-engine rva=0x%llx ptr=0x%llx fov=%.2f view-matrix=0x%llx\n",
         static_cast<unsigned long long>(*rva_out),
         static_cast<unsigned long long>(hits[0].ptr), hits[0].fov,
         static_cast<unsigned long long>(hits[0].offset));
      return true;
   }
   if (hitCount != 0 || overflow) {
      log("MANUALMAP dump visual-engine ambiguous hits=%d overflow=%u\n",
         hitCount, overflow ? 1U : 0U);
   }
   return false;
}

} // namespace

// The three entry points below have external linkage: the injector calls them
// through MSOffsetDump.h.  Everything they use stays in the unnamed namespace
// above, which is visible here for unqualified lookup.
bool dump_offsets(std::uint32_t pid, const std::filesystem::path &outDirectory,
   std::wstring *error, bool shipKit)
{
   const auto fail = [error](const wchar_t *text) {
      if (error != nullptr) *error = text;
      return false;
   };
   Handle process(OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, pid));
   if (!process) {
      if (error != nullptr) {
         wchar_t text[128]{};
         std::swprintf(text, 128, L"OpenProcess failed with error %lu", GetLastError());
         *error = text;
      }
      return false;
   }
   ModuleRange ranges[192]{};
   const std::size_t moduleCount = module_ranges(pid, ranges, 192);
   if (moduleCount == 0) return fail(L"module snapshot returned no modules");
   const ModuleRange *client = client_range(ranges, moduleCount);
   if (client == nullptr) return fail(L"the client image is not loaded in that process");
   const ModuleRange *clientDll = named_range(ranges, moduleCount, L"RobloxPlayerBeta.dll");
   if (clientDll == nullptr) return fail(L"the client DLL is not loaded in that process");
   const ModuleRange *dxgi = named_range(ranges, moduleCount, L"dxgi.dll");
   const ModuleRange *d3d11 = named_range(ranges, moduleCount, L"d3d11.dll");

   OffsetDump dump{};
   dump.clientBase = client->base;
   dump.clientSize = client->size;
   wcsncpy_s(dump.clientName, 64, client->name, _TRUNCATE);
   std::uint32_t imageSize = 0;
   if (image_identity(process.get(), client->base, &dump.clientTimestamp, &imageSize)
       && imageSize != 0)
      dump.clientSize = imageSize;
   std::uint32_t clientDllSize = 0;
   if (!image_identity(process.get(), clientDll->base, &dump.clientDllTimestamp,
          &clientDllSize)
       || clientDllSize == 0)
      return fail(L"the client DLL PE identity could not be read");
   dump.clientDllSize = clientDllSize;
   if (dxgi != nullptr) {
      dump.dxgiBase = dxgi->base;
      dump.dxgiSize = dxgi->size;
      std::uint32_t stamp = 0, size = 0;
      if (image_identity(process.get(), dxgi->base, &stamp, &size)) {
         dump.dxgiTimestamp = stamp;
         if (size != 0) dump.dxgiSize = size;
      }
   }
   if (d3d11 != nullptr) {
      dump.d3d11Base = d3d11->base;
      dump.d3d11Size = d3d11->size;
      std::uint32_t stamp = 0, size = 0;
      if (image_identity(process.get(), d3d11->base, &stamp, &size)) {
         dump.d3d11Timestamp = stamp;
         if (size != 0) dump.d3d11Size = size;
      }
   }

   // The live route, from the client's own bridge page: the slot-33 body publishes
   // the table it is called through, that table's clear entry and the entry the
   // host replaced.  Nothing here has to guess which d3d11 table the client uses -
   // its immediate context is a heap copy that need not equal any module table.
   {
      std::uintptr_t bridge = 0;
      DWORD bridgeBytes = 0;
      std::uint64_t record[3]{};
      SIZE_T got = 0;
      const bool haveBridge = manual_map_bridge_address(pid, &bridge, &bridgeBytes)
         && bridge != 0 && bridgeBytes > ::psbridge::kOmClear + 8;
      if (haveBridge) {
         // patchom returns as soon as the slot is written; the stub publishes the
         // live record on the first OM bind after that, which can lag a frame or
         // two while the client is still loading.  Wait briefly for the record
         // instead of turning a healthy client into a missing OM route.
         bool haveRecord = false;
         for (int attempt = 0; attempt < 20; ++attempt) {
            got = 0;
            if (ReadProcessMemory(process.get(),
                   reinterpret_cast<LPCVOID>(bridge + ::psbridge::kOmOriginal), record,
                   sizeof(record), &got) && got == sizeof(record)
                && record[0] != 0 && record[2] != 0) {
               haveRecord = true;
               break;
            }
            Sleep(250);
         }
         if (haveRecord) {
            dump.omTableObject = record[1];
            if (d3d11 != nullptr && record[2] >= d3d11->base
                && record[2] < d3d11->base + d3d11->size)
               dump.omClearRva = record[2] - d3d11->base;
            if (d3d11 != nullptr && record[0] >= d3d11->base
                && record[0] < d3d11->base + d3d11->size)
               dump.omForwardRva = record[0] - d3d11->base;
            log("MANUALMAP dump om live table=0x%llx clear-rva=0x%llx forward-rva=0x%llx\n",
               static_cast<unsigned long long>(dump.omTableObject),
               static_cast<unsigned long long>(dump.omClearRva),
               static_cast<unsigned long long>(dump.omForwardRva));
         } else {
            log("MANUALMAP dump om live=absent (bridge record never filled)\n");
         }
      } else {
         log("MANUALMAP dump om live=absent (stub not mapped, or no bridge page)\n");
      }
   }
   // No bridge record means no stub to read the route from, so walk the client
   // instead: the swapchain's own table names Present, and the reference graph
   // from that swapchain names the game-side wrapper the overlay hooks.  This is
   // the scan format 3 dropped.  It is only run when the record is missing - it
   // reads gigabytes of the client, and the launcher polls this command.  Both
   // passes are byte-capped and report their work on the next line.
   if (dump.omClearRva == 0 || dump.omForwardRva == 0) {
      DWORD64 swapchain = 0;
      std::size_t presentScanBytes = 0;
      std::size_t referenceScanBytes = 0;
      const DWORD64 present = discover_remote_present(process.get(), pid, &swapchain,
         &presentScanBytes);
      if (present != 0 && dxgi != nullptr && present >= dxgi->base
          && present < dxgi->base + dxgi->size) {
         dump.presentRva = present - dxgi->base;
      }
      dump.swapchainObject = swapchain;
      if (swapchain != 0) {
         WrapperHit hits[4]{};
         const std::size_t found = scan_swapchain_references(process.get(), swapchain,
            client->base, client->size, hits, 4, &referenceScanBytes);
         if (found != 0) {
            dump.wrapperObject = hits[0].base;
            // The table sits in whichever module owns that COM object - on this
            // build it is d3d11's, not the client image - so record it against
            // the module that actually holds it rather than assuming the client.
            if (d3d11 != nullptr && hits[0].table >= d3d11->base
                && hits[0].table < d3d11->base + d3d11->size)
               dump.wrapperTableRva = hits[0].table - d3d11->base;
            else if (hits[0].table >= client->base && hits[0].table < client->base + client->size)
               dump.wrapperTableRva = hits[0].table - client->base;
         }
      }
      log("MANUALMAP dump fallback scan reason=no-bridge-record present-bytes=%llu reference-bytes=%llu\n",
         static_cast<unsigned long long>(presentScanBytes),
         static_cast<unsigned long long>(referenceScanBytes));
      log("MANUALMAP dump swapchain present-rva=0x%llx swapchain=0x%llx wrapper=0x%llx wrapper-table-rva=0x%llx\n",
         static_cast<unsigned long long>(dump.presentRva),
         static_cast<unsigned long long>(dump.swapchainObject),
         static_cast<unsigned long long>(dump.wrapperObject),
         static_cast<unsigned long long>(dump.wrapperTableRva));
   }
   // The camera global only carries a valid matrix once the client has built its
   // scene.  Retry briefly; a freshly booted client can still be on its loading
   // screen when the route is already armed.
   for (int attempt = 0; attempt < 8; ++attempt) {
      if (discover_visual_engine_rva(process.get(), *client, &dump.visualEngineRva,
             &dump.visualEngineViewMatrix))
         break;
      if (attempt == 0) log("MANUALMAP dump visual-engine=waiting\n");
      Sleep(500);
   }
   if (dump.visualEngineRva == 0) log("MANUALMAP dump visual-engine=absent\n");
   log("MANUALMAP dump client=%ls base=0x%llx size=0x%llx stamp=%08lx dll-size=0x%llx dll-stamp=%08lx\n",
      dump.clientName,
      static_cast<unsigned long long>(dump.clientBase),
      static_cast<unsigned long long>(dump.clientSize), dump.clientTimestamp,
      static_cast<unsigned long long>(dump.clientDllSize), dump.clientDllTimestamp);
   if (!offsets_complete(dump)) {
      log("MANUALMAP dump incomplete om=%llu/%llu camera=%llu/%llu dll=%llu\n",
         static_cast<unsigned long long>(dump.omClearRva),
         static_cast<unsigned long long>(dump.omForwardRva),
         static_cast<unsigned long long>(dump.visualEngineRva),
         static_cast<unsigned long long>(dump.visualEngineViewMatrix),
         static_cast<unsigned long long>(dump.clientDllSize));
      return fail(L"the dump is missing required route or camera offsets");
   }

   std::error_code ignored{};
   std::filesystem::create_directories(outDirectory, ignored);
   if (!std::filesystem::exists(outDirectory, ignored))
      return fail(L"the output directory could not be created");

   std::string json = "{\n";
   json += "  \"format\": " + std::to_string(dump.format) + ",\n";
   json += "  \"client_size\": \"" + hex_value(dump.clientSize) + "\",\n";
   json += "  \"client_stamp\": \"" + hex_value(dump.clientTimestamp) + "\",\n";
   json += "  \"client_base\": \"" + hex_value(dump.clientBase) + "\",\n";
   json += "  \"client_dll_size\": \"" + hex_value(dump.clientDllSize) + "\",\n";
   json += "  \"client_dll_stamp\": \"" + hex_value(dump.clientDllTimestamp) + "\",\n";
   json += "  \"dxgi_base\": \"" + hex_value(dump.dxgiBase) + "\",\n";
   json += "  \"dxgi_size\": \"" + hex_value(dump.dxgiSize) + "\",\n";
   json += "  \"dxgi_stamp\": \"" + hex_value(dump.dxgiTimestamp) + "\",\n";
   json += "  \"d3d11_base\": \"" + hex_value(dump.d3d11Base) + "\",\n";
   json += "  \"d3d11_size\": \"" + hex_value(dump.d3d11Size) + "\",\n";
   json += "  \"d3d11_stamp\": \"" + hex_value(dump.d3d11Timestamp) + "\",\n";

   json += "  \"om_anchor_slot\": " + std::to_string(dump.omAnchorSlot) + ",\n";
   json += "  \"om_forward_slot\": " + std::to_string(dump.omForwardSlot) + ",\n";
   json += "  \"om_table_object\": \"" + hex_value(dump.omTableObject) + "\",\n";
   json += "  \"om_clear_rva\": \"" + hex_value(dump.omClearRva) + "\",\n";
   json += "  \"om_forward_rva\": \"" + hex_value(dump.omForwardRva) + "\",\n";
   json += "  \"present_rva\": \"" + hex_value(dump.presentRva) + "\",\n";
   json += "  \"swapchain_object\": \"" + hex_value(dump.swapchainObject) + "\",\n";
   json += "  \"wrapper_object\": \"" + hex_value(dump.wrapperObject) + "\",\n";
   json += "  \"wrapper_table_rva\": \"" + hex_value(dump.wrapperTableRva) + "\",\n";
   json += "  \"visual_engine_rva\": \"" + hex_value(dump.visualEngineRva) + "\",\n";
   json += "  \"visual_engine_view_matrix\": \"" + hex_value(dump.visualEngineViewMatrix) + "\"\n";
   json += "}\n";
   if (!write_text_file(outDirectory / L"offsets.json", json))
      return fail(L"offsets.json could not be written");

   std::string header = "// generated by prismshade-injector dump -- do not edit\n";
   header += "#pragma once\n\n#include <cstdint>\n\n";
   header += "namespace prismshade::offsets {\n";
   header += "inline constexpr std::uint64_t ClientSize = " + hex_value(dump.clientSize) + ";\n";
   header += "inline constexpr std::uint32_t ClientStamp = " + hex_value(dump.clientTimestamp) + ";\n";
   header += "inline constexpr std::uint64_t ClientDllSize = " + hex_value(dump.clientDllSize) + ";\n";
   header += "inline constexpr std::uint32_t ClientDllStamp = " + hex_value(dump.clientDllTimestamp) + ";\n";
   header += "inline constexpr std::uint32_t D3d11Stamp = " + hex_value(dump.d3d11Timestamp) + ";\n";
   header += "inline constexpr std::uint32_t DxgiStamp = " + hex_value(dump.dxgiTimestamp) + ";\n";

   header += "// The OM route: anchor the context table on slot 53, write slots 33/34.\n";
   header += "inline constexpr std::uint32_t OmAnchorSlot = " + std::to_string(dump.omAnchorSlot) + ";\n";
   header += "inline constexpr std::uint32_t OmForwardSlot = " + std::to_string(dump.omForwardSlot) + ";\n";
   header += "inline constexpr std::uint64_t OmClearRva = " + hex_value(dump.omClearRva) + ";\n";
   header += "inline constexpr std::uint64_t OmForwardRva = " + hex_value(dump.omForwardRva) + ";\n";
   header += "// The swapchain route: Present and the wrapper's table are build-durable.\n";
   header += "inline constexpr std::uint64_t PresentRva = " + hex_value(dump.presentRva) + ";\n";
   header += "inline constexpr std::uint64_t WrapperTableRva = " + hex_value(dump.wrapperTableRva) + ";\n";
   header += "// Measured camera: client RVA -> VisualEngine*, and the view-matrix offset.\n";
   header += "inline constexpr std::uint64_t VisualEngineRva = " + hex_value(dump.visualEngineRva) + ";\n";
   header += "inline constexpr std::uint64_t VisualEngineViewMatrix = " + hex_value(dump.visualEngineViewMatrix) + ";\n";
   header += "} // namespace prismshade::offsets\n";
   if (!write_text_file(outDirectory / L"offsets.h", header))
      return fail(L"offsets.h could not be written");

   // Ship the kit next to the offsets so the folder is self-contained.  A cache
   // entry the runtime fills per build is read back as offsets.json alone, so the
   // 100-plus MB of binaries beside it would be pure waste.
   wchar_t modulePath[MAX_PATH]{};
   if (shipKit && GetModuleFileNameW(nullptr, modulePath, MAX_PATH) != 0) {
      const std::filesystem::path source = std::filesystem::path(modulePath).parent_path();
      const std::filesystem::path target = outDirectory / L"bin";
      std::filesystem::create_directories(target, ignored);
      std::size_t copied = 0;
      for (const auto &entry : std::filesystem::directory_iterator(source, ignored)) {
         if (!entry.is_regular_file(ignored)) continue;
         const std::uintmax_t bytes = entry.file_size(ignored);
         if (bytes == 0 || bytes > 256ull * 1024ull * 1024ull) continue;
         if (entry.path().extension() == L".log") continue;
         std::error_code copyError{};
         std::filesystem::copy_file(entry.path(), target / entry.path().filename(),
            std::filesystem::copy_options::overwrite_existing, copyError);
         if (!copyError) ++copied;
      }
      log("MANUALMAP dump copied=%zu into=%ls\n", copied, target.c_str());
   }
   log("MANUALMAP dump wrote %ls\n", outDirectory.c_str());
   return true;
}

bool load_offsets(const std::filesystem::path &path, OffsetDump *out, std::wstring *error)
{
   if (out == nullptr) return false;
   std::ifstream stream(path, std::ios::binary);
   if (!stream) {
      if (error != nullptr) *error = L"the offset file could not be opened";
      return false;
   }
   stream.seekg(0, std::ios::end);
   const std::streamoff size = stream.tellg();
   stream.seekg(0, std::ios::beg);
   if (size <= 0 || size > (1 << 20)) {
      if (error != nullptr) *error = L"the offset file has an unusable size";
      return false;
   }
   std::string text(static_cast<std::size_t>(size), '\0');
   stream.read(text.data(), size);

   OffsetDump dump{};
   // The only required field is the build identity: a dump with no OM route
   // recorded (no client was armed when it ran) is still a valid record of which
   // build it came from, and the OM keys are read when they are there.
   std::uint64_t clientSize = 0;
   if (!json_hex(text, "\"client_size\"", &clientSize)) {
      if (error != nullptr) *error = L"the offset file is missing required fields";
      return false;
   }
   std::uint64_t clientStamp = 0;
   json_hex(text, "\"client_stamp\"", &clientStamp);
   std::uint64_t value = 0;
   if (json_dec(text, "\"format\"", &value)) dump.format = static_cast<std::uint32_t>(value);
   if (json_hex(text, "\"client_dll_size\"", &value)) dump.clientDllSize = value;
   if (json_hex(text, "\"client_dll_stamp\"", &value))
      dump.clientDllTimestamp = static_cast<std::uint32_t>(value);
   if (json_hex(text, "\"dxgi_stamp\"", &value))
      dump.dxgiTimestamp = static_cast<std::uint32_t>(value);
   if (json_hex(text, "\"d3d11_stamp\"", &value))
      dump.d3d11Timestamp = static_cast<std::uint32_t>(value);
   if (json_hex(text, "\"dxgi_size\"", &value)) dump.dxgiSize = value;
   if (json_hex(text, "\"d3d11_size\"", &value)) dump.d3d11Size = value;
   if (json_dec(text, "\"om_anchor_slot\"", &value)) dump.omAnchorSlot = static_cast<std::uint32_t>(value);
   if (json_dec(text, "\"om_forward_slot\"", &value)) dump.omForwardSlot = static_cast<std::uint32_t>(value);
   if (json_hex(text, "\"om_table_object\"", &value)) dump.omTableObject = value;
   if (json_hex(text, "\"om_clear_rva\"", &value)) dump.omClearRva = value;
   if (json_hex(text, "\"om_forward_rva\"", &value)) dump.omForwardRva = value;
   if (json_hex(text, "\"present_rva\"", &value)) dump.presentRva = value;
   if (json_hex(text, "\"swapchain_object\"", &value)) dump.swapchainObject = value;
   if (json_hex(text, "\"wrapper_object\"", &value)) dump.wrapperObject = value;
   if (json_hex(text, "\"wrapper_table_rva\"", &value)) dump.wrapperTableRva = value;
   if (json_hex(text, "\"visual_engine_rva\"", &value)) dump.visualEngineRva = value;
   if (json_hex(text, "\"visual_engine_view_matrix\"", &value)) dump.visualEngineViewMatrix = value;
   dump.clientSize = clientSize;
   dump.clientTimestamp = static_cast<std::uint32_t>(clientStamp);
   *out = dump;
   return true;
}

bool offsets_complete(const OffsetDump &dump)
{
   if (dump.format < 5) return false;
   if (dump.clientSize == 0 || dump.clientTimestamp == 0) return false;
   if (dump.clientDllSize == 0 || dump.clientDllTimestamp == 0) return false;
   if (dump.dxgiSize == 0 || dump.d3d11Size == 0 || dump.d3d11Timestamp == 0) return false;
   if (dump.omAnchorSlot != 53 || dump.omForwardSlot != 33) return false;
   if (dump.omClearRva == 0 || dump.omForwardRva == 0) return false;
   if (dump.omClearRva >= dump.d3d11Size || dump.omForwardRva >= dump.d3d11Size) return false;
   if (dump.visualEngineRva == 0 || dump.visualEngineRva >= dump.clientSize) return false;
   if (dump.visualEngineViewMatrix == 0 || dump.visualEngineViewMatrix >= 0x4000
       || (dump.visualEngineViewMatrix & 7) != 0)
      return false;
   return true;
}

bool offsets_match_build(const OffsetDump &dump, std::uint32_t pid)
{
   if (dump.clientSize == 0) return false;
   Handle process(OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, pid));
   if (!process) return false;
   ModuleRange ranges[192]{};
   const std::size_t count = module_ranges(pid, ranges, 192);
   const ModuleRange *client = client_range(ranges, count);
   if (client == nullptr) return false;
   std::uint32_t stamp = 0;
   std::uint32_t imageSize = 0;
   if (!image_identity(process.get(), client->base, &stamp, &imageSize)) return false;
   if (imageSize != 0 && dump.clientSize != static_cast<std::uint64_t>(imageSize)) return false;
   if (dump.clientTimestamp != 0 && dump.clientTimestamp != stamp) return false;

   const ModuleRange *clientDll = named_range(ranges, count, L"RobloxPlayerBeta.dll");
   if (clientDll == nullptr) return false;
   std::uint32_t dllStamp = 0, dllSize = 0;
   if (!image_identity(process.get(), clientDll->base, &dllStamp, &dllSize)) return false;
   if (dump.clientDllSize != 0 && dump.clientDllSize != static_cast<std::uint64_t>(dllSize))
      return false;
   if (dump.clientDllTimestamp != 0 && dump.clientDllTimestamp != dllStamp) return false;
   if (dump.format >= 5 && (dump.clientDllSize == 0 || dump.clientDllTimestamp == 0))
      return false;

   const auto matches_module = [&](const wchar_t *name, std::uint64_t expectedSize,
                                  std::uint32_t expectedStamp) -> bool {
      if (expectedSize == 0 && expectedStamp == 0) return true;
      const ModuleRange *module = named_range(ranges, count, name);
      if (module == nullptr) return false;
      std::uint32_t liveStamp = 0, liveSize = 0;
      if (!image_identity(process.get(), module->base, &liveStamp, &liveSize)) return false;
      if (expectedSize != 0 && expectedSize != static_cast<std::uint64_t>(liveSize)) return false;
      if (expectedStamp != 0 && expectedStamp != liveStamp) return false;
      return true;
   };
   if (!matches_module(L"dxgi.dll", dump.format >= 5 ? dump.dxgiSize : 0,
          dump.dxgiTimestamp))
      return false;
   if (!matches_module(L"d3d11.dll", dump.format >= 5 ? dump.d3d11Size : 0,
          dump.d3d11Timestamp))
      return false;
   return true;
}

bool client_build_identity(std::uint32_t pid, std::uint64_t *size, std::uint32_t *stamp)
{
   Handle process(OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, pid));
   if (!process) return false;
   ModuleRange ranges[192]{};
   const std::size_t count = module_ranges(pid, ranges, 192);
   const ModuleRange *client = client_range(ranges, count);
   if (client == nullptr) return false;
   std::uint32_t localStamp = 0;
   std::uint32_t localSize = 0;
   if (!image_identity(process.get(), client->base, &localStamp, &localSize)) return false;
   if (localSize == 0) return false;
   if (size != nullptr) *size = localSize;
   if (stamp != nullptr) *stamp = localStamp;
   return true;
}

namespace {

// ── thread hijack helpers ─────────────────────────────────────────────────────

struct HijackedThread {
   Handle thread;
   alignas(16) CONTEXT saved{};
   bool suspended = false;
};

bool try_hijack(DWORD tid, HijackedThread &out)
{
   Handle thread(nt::open_thread(tid, THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT
      | THREAD_SET_CONTEXT | THREAD_QUERY_INFORMATION));
   if (!thread) return false;

   ULONG previous = 0;
   if (!nt::succeeded(nt::NtSuspendThread(thread.get(), &previous))) return false;

   alignas(16) CONTEXT context{};
   context.ContextFlags = CONTEXT_FULL;
   if (!nt::succeeded(nt::NtGetContextThread(thread.get(), &context))) {
      nt::NtResumeThread(thread.get(), nullptr);
      return false;
   }
   // Skip threads deep in kernel wait (Rip in kernel space — high bits set).
   if (context.Rip > 0x0000800000000000ULL) {
      nt::NtResumeThread(thread.get(), nullptr);
      return false;
   }
   out.saved = context;
   out.suspended = true;
   out.thread = std::move(thread);
   return true;
}

// Prefer the process's main thread (its id equals the pid): it owns the largest
// benign stack and is normally parked in the message loop, so borrowing it for
// one call is less disruptive than commandeering a worker or watchdog thread.
bool pick_thread(DWORD targetPid, HijackedThread &out)
{
   Handle snap(CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0));
   if (!snap) return false;

   THREADENTRY32 entry{};
   entry.dwSize = sizeof(entry);

   if (!Thread32First(snap.get(), &entry)) return false;

   // Main thread first, then a bounded list of workers.  Trying several beats
   // committing to one: a single unstoppable or kernel-parked thread used to
   // fail the whole mapping while the process still had usable ones.
   constexpr std::size_t kMaxCandidates = 8;
   DWORD mainThread = 0;
   DWORD candidates[kMaxCandidates]{};
   std::size_t candidateCount = 0;

   do {
      if (entry.th32OwnerProcessID != targetPid) continue;
      if (entry.th32ThreadID == targetPid) {
         mainThread = entry.th32ThreadID;
      } else if (candidateCount < kMaxCandidates) {
         candidates[candidateCount++] = entry.th32ThreadID;
      }
   } while (Thread32Next(snap.get(), &entry));

   if (mainThread != 0 && try_hijack(mainThread, out)) return true;
   for (std::size_t i = 0; i < candidateCount; ++i) {
      if (try_hijack(candidates[i], out)) return true;
   }
   return false;
}

// ── event name ────────────────────────────────────────────────────────────────
// The event is session-local and carries no product string; a fixed name is a
// static signature and a named-object breadcrumb.
void make_event_name(wchar_t *name, std::size_t count)
{
   LARGE_INTEGER counter{};
   QueryPerformanceCounter(&counter);
   const std::uint64_t value = GetTickCount64()
      ^ (static_cast<std::uint64_t>(GetCurrentProcessId()) << 32)
      ^ static_cast<std::uint64_t>(counter.QuadPart)
      ^ static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&counter));
   std::swprintf(name, count, L"Local\\%016llx", static_cast<unsigned long long>(value));
}

// ── mapper ────────────────────────────────────────────────────────────────────

bool map_internal(HANDLE process, DWORD targetPid, const std::filesystem::path &dllPath, bool start)
{
   // ── 1. read file ──────────────────────────────────────────────────────────
   auto image = read_file(dllPath);
   if (image.empty()) {
      log("MANUALMAP read-failed path=%ls\n", dllPath.c_str());
      return false;
   }
   // The shipped payload is sealed (tools/harden/seal.py): what sits on disk is
   // not a PE file, so no static reader gets its headers, sections or strings.
   // Unseal first, in memory, before any of the PE validation below.
   if (!prismshade::windows::unseal_payload(image)) {
      log("MANUALMAP unseal-failed bytes=%llu\n",
         static_cast<unsigned long long>(image.size()));
      return false;
   }

   if (image.size() < sizeof(IMAGE_DOS_HEADER)) {
      log("MANUALMAP file-too-small bytes=%llu\n",
         static_cast<unsigned long long>(image.size()));
      return false;
   }
   auto *dos = reinterpret_cast<IMAGE_DOS_HEADER *>(image.data());
   if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
      log("MANUALMAP bad-dos-signature\n");
      return false;
   }
   // e_lfanew is attacker/file controlled: a truncated or crafted file must be
   // refused here instead of producing an out-of-bounds NT header read.
   const std::size_t ntOffset = static_cast<std::size_t>(dos->e_lfanew);
   if (ntOffset < sizeof(IMAGE_DOS_HEADER)
      || ntOffset > image.size()
      || sizeof(IMAGE_NT_HEADERS64) > image.size() - ntOffset) {
      log("MANUALMAP bad-e-lfanew offset=%llu\n",
         static_cast<unsigned long long>(ntOffset));
      return false;
   }
   auto &nt = *reinterpret_cast<IMAGE_NT_HEADERS64 *>(image.data() + ntOffset);
   if (nt.Signature != IMAGE_NT_SIGNATURE
      || nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64) {
      log("MANUALMAP bad-pe-signature-or-machine\n");
      return false;
   }
   if (nt.FileHeader.NumberOfSections == 0 || nt.FileHeader.NumberOfSections > 96
      || nt.OptionalHeader.SizeOfImage == 0
      || nt.OptionalHeader.SizeOfImage > 256 * 1024 * 1024) {
      log("MANUALMAP implausible-image sections=%u size=%lu\n",
         static_cast<unsigned>(nt.FileHeader.NumberOfSections),
         static_cast<unsigned long>(nt.OptionalHeader.SizeOfImage));
      return false;
   }
   // Every PE structure below is an offset into something: a section into the
   // mapped view, a raw range into the file, an import into the image.  Bound
   // them all here, once, and refuse instead of skipping.
   {
      const std::size_t declared = nt.OptionalHeader.SizeOfImage;
      const std::size_t sectionTable = ntOffset + sizeof(IMAGE_NT_HEADERS64);
      if ((declared & 0xFFF) != 0
         || nt.OptionalHeader.SizeOfHeaders == 0
         || nt.OptionalHeader.SizeOfHeaders > declared
         || nt.OptionalHeader.SizeOfHeaders > image.size()
         || sectionTable > image.size()
         || static_cast<std::size_t>(nt.FileHeader.NumberOfSections)
               > (image.size() - sectionTable) / sizeof(IMAGE_SECTION_HEADER)) {
         log("MANUALMAP header-out-of-bounds headers=%lu image=%llu file=%llu\n",
            static_cast<unsigned long>(nt.OptionalHeader.SizeOfHeaders),
            static_cast<unsigned long long>(declared),
            static_cast<unsigned long long>(image.size()));
         return false;
      }
      const auto *checkedSection = IMAGE_FIRST_SECTION(&nt);
      for (WORD i = 0; i < nt.FileHeader.NumberOfSections; ++i, ++checkedSection) {
         const DWORD span = checkedSection->Misc.VirtualSize
            ? checkedSection->Misc.VirtualSize : checkedSection->SizeOfRawData;
         if (span == 0) continue;
         if (checkedSection->VirtualAddress >= declared
            || span > declared - checkedSection->VirtualAddress) {
            log("MANUALMAP section-out-of-bounds index=%u va=0x%lx size=0x%lx image=0x%llx\n",
               static_cast<unsigned>(i),
               static_cast<unsigned long>(checkedSection->VirtualAddress),
               static_cast<unsigned long>(span),
               static_cast<unsigned long long>(declared));
            return false;
         }
      }
   }

   const DWORD imageSize = nt.OptionalHeader.SizeOfImage;
   const ULONGLONG preferred = nt.OptionalHeader.ImageBase;
   const DWORD headerSize = nt.OptionalHeader.SizeOfHeaders;

   if (!nt::initialize()) {
      log("MANUALMAP syscall-init-failed\n");
      return false;
   }

   // ── 2. create section + map into target (section-backed VAD, not private) ──
   // A pagefile-backed SEC_COMMIT section gives the region a section-backed
   // ("mapped") VAD entry instead of a private VirtualAlloc RWX allocation.
   // SEC_IMAGE cannot be used for an anonymous section: it requires a file
   // handle for a real image section and fails with
   // STATUS_INVALID_FILE_FOR_SECTION (0xC0000020) without one.
   void *remoteBase = nullptr;
   bool mappedNow = false;
   if (!start) {
      const auto cached = remoteBases.find(targetPid);
      if (cached != remoteBases.end()) {
         const std::uint64_t current = process_creation_time(targetPid);
         if (current != 0 && cached->second.creation == current) {
            remoteBase = reinterpret_cast<void *>(cached->second.base);
            log("MANUALMAP reusing remote-base=%p\n", remoteBase);
         } else {
            log("MANUALMAP cached-base-stale pid=%lu\n", targetPid);
            remoteBases.erase(cached);
         }
      }
   }

   const DWORD viewSizeTotal = imageSize + kSlackSize;

   if (!remoteBase) {
      // Private commit, not a section view.  A MEM_MAPPED executable region in
      // a process that never loaded that image from disk is a structural tell:
      // it has a section object behind it and a VAD type no ordinary allocation
      // in the target shares.  Private pages look like the target's own memory.
      void *view = VirtualAllocEx(process, nullptr, viewSizeTotal,
         MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
      if (view == nullptr) {
         log("MANUALMAP alloc-failed error=%lu\n", GetLastError());
         return false;
      }
      remoteBase = view;
      mappedNow = true;
      log("MANUALMAP mapped private-base=%p size=%lu\n", remoteBase,
         static_cast<unsigned long>(viewSizeTotal));
   }

   auto *remoteBytes = static_cast<std::uint8_t *>(remoteBase);
   const std::ptrdiff_t delta = static_cast<std::ptrdiff_t>(
      reinterpret_cast<std::uintptr_t>(remoteBase) - static_cast<std::uintptr_t>(preferred));

   const auto bail = [&]() -> bool {
      if (mappedNow) VirtualFreeEx(process, remoteBase, 0, MEM_RELEASE);
      return false;
   };

   // ── 3. build virtual-layout shadow ────────────────────────────────────────
   // Raw PE files have sections at PointerToRawData offsets; relocations,
   // imports and the entry lookup all use RVAs.  Build a SizeOfImage buffer
   // laid out as the loader would, patch it, then flush it.
   std::vector<std::uint8_t> virt(imageSize, 0);
   {
      const DWORD headerBytes = (headerSize < image.size()) ? headerSize
         : static_cast<DWORD>(image.size());
      std::memcpy(virt.data(), image.data(), headerBytes);
      auto *section = IMAGE_FIRST_SECTION(
         reinterpret_cast<IMAGE_NT_HEADERS64 *>(virt.data() + dos->e_lfanew));
      for (WORD i = 0; i < nt.FileHeader.NumberOfSections; ++i, ++section) {
         if (section->SizeOfRawData == 0 || section->PointerToRawData == 0) continue;
         if (section->PointerToRawData >= image.size()) continue;
         const DWORD available = static_cast<DWORD>(image.size()) - section->PointerToRawData;
         const DWORD toCopy = (section->SizeOfRawData < available) ? section->SizeOfRawData : available;
         if (section->VirtualAddress >= imageSize) continue;
         if (toCopy > imageSize - section->VirtualAddress) continue;
         std::memcpy(virt.data() + section->VirtualAddress,
            image.data() + section->PointerToRawData, toCopy);
      }
   }
   auto &ntv = *reinterpret_cast<IMAGE_NT_HEADERS64 *>(virt.data() + dos->e_lfanew);

   // ── 4. entry RVA from the image we are about to map ──────────────────────
   // Export names are compared against the on-disk export table, so their
   // literals are the most damning strings in the binary: hidden here.
   // The depth image is never asked to do its work on the thread that delivered
   // it: it is entered once, starts a thread it owns, and returns.  That is the
   // shape the working reference internal uses, and it is the one that does not
   // put a borrowed pool worker at risk.
   const std::string entryStorage = start ? PS_OBF("DxCacheStartThread")
      : PS_OBF("DxCacheEnd");
   const char *entryName = entryStorage.c_str();
   DWORD entryRva = 0;
   if (!find_export_rva(virt.data(), virt.size(), ntv, entryName, entryRva)) {
      // The depth image exports its runtime; the producer image exports nothing
      // and does its work from DllMain.  A payload with no runtime export is
      // entered at its own entry point rather than refused, which keeps one
      // delivery path for both images.
      entryRva = ntv.OptionalHeader.AddressOfEntryPoint;
      log("MANUALMAP export-not-found name=%s using-entry=0x%x\n", entryName,
         static_cast<unsigned>(entryRva));
      if (entryRva == 0) return bail();
   }
   // The entry has to be a mapped, executable byte of this image: a forwarded
   // export or a crafted table can name an RVA past SizeOfImage, and the stub
   // would jump to unmapped memory in the client.
   if (entryRva >= imageSize || !rva_in_executable_section(ntv, entryRva)) {
      log("MANUALMAP entry-out-of-image rva=0x%x image=0x%lx\n",
         static_cast<unsigned>(entryRva), static_cast<unsigned long>(imageSize));
      return bail();
   }
   const std::uintptr_t remoteEntry = reinterpret_cast<std::uintptr_t>(remoteBase) + entryRva;

   // ── 5. relocations, imports, export erasure, cookie ──────────────────────
   apply_relocs(virt.data(), virt.size(), ntv, delta);
   if (!resolve_imports(virt.data(), virt.size(), ntv)) return bail();
   erase_export_directory(virt, ntv);
   seed_security_cookie(virt, ntv, reinterpret_cast<std::uintptr_t>(remoteBase),
      static_cast<std::uintptr_t>(preferred));
   clear_control_flow_guard(virt, ntv);
   scrub_image_metadata(virt, ntv);

   if (mappedNow) {
      // Headers are zeroed in the image before they ever cross into the target;
      // there is no window where an MZ/PE signature is resident.
      std::vector<std::uint8_t> zeroHeaders(headerSize, 0);
      if (!write_remote(process, remoteBytes, zeroHeaders.data(), zeroHeaders.size())) {
         log("MANUALMAP write-headers-failed error=%lu\n", GetLastError());
         return bail();
      }

      auto *section = IMAGE_FIRST_SECTION(&ntv);
      for (WORD i = 0; i < ntv.FileHeader.NumberOfSections; ++i, ++section) {
         const DWORD virtualSize = section->Misc.VirtualSize ? section->Misc.VirtualSize
            : section->SizeOfRawData;
         if (virtualSize == 0) continue;
         // Bounded above; a raw range that is not in the file is a forged
         // header, and skipping it would leave the view half written.
         if (section->VirtualAddress >= imageSize
            || virtualSize > imageSize - section->VirtualAddress)
            return bail();
         if (section->PointerToRawData != 0 && section->SizeOfRawData != 0
            && (section->PointerToRawData >= image.size()
               || section->SizeOfRawData > image.size() - section->PointerToRawData))
            return bail();
         if (!write_remote(process, remoteBytes + section->VirtualAddress,
               virt.data() + section->VirtualAddress, virtualSize)) {
            log("MANUALMAP write-section-failed section=%u error=%lu\n",
               static_cast<unsigned>(i), GetLastError());
            return bail();
         }
      }
   }

   // ── 6. completion event ───────────────────────────────────────────────────
   wchar_t eventName[128]{};
   make_event_name(eventName, 128);
   Handle localEvent(CreateEventW(nullptr, FALSE, FALSE, eventName));
   if (!localEvent) {
      log("MANUALMAP event-create-failed error=%lu\n", GetLastError());
      return bail();
   }

   // ── 7. payload + entry stub, both inside the section slack ────────────────
   auto *stubPage = remoteBytes + imageSize;
   auto *dataPage = remoteBytes + imageSize + kStubPage;
   auto *payload  = dataPage;
   auto *control  = dataPage + kControlOffset;
   // The argument and the control block get their own private page instead of a
   // slot in the mapped view.  Section protections are applied after this point,
   // and a stub whose first store lands on a re-protected page dies before the
   // entry is ever called (observed: entry thread exit 0xc000029c, no ps_rt).
   auto *privateData = static_cast<std::uint8_t *>(VirtualAllocEx(process, nullptr,
      0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
   if (privateData != nullptr) {
      payload = privateData;
      control = privateData + kControlOffset;
   }

   ManualMapArg argument{};
   argument.structSize = sizeof(ManualMapArg);
   wcsncpy_s(argument.eventName, 128, eventName, 127);
   argument.imageBase   = reinterpret_cast<DWORD64>(remoteBase);
   argument.excDirRva   = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].VirtualAddress;
   argument.excDirSize  = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].Size;
   argument.crtEntryRva = nt.OptionalHeader.AddressOfEntryPoint;
   // Both are RVAs the runtime will register or jump to: bound them against
   // the image before they cross the process boundary.
   if (argument.excDirRva != 0
      && (argument.excDirRva >= imageSize
         || argument.excDirSize > imageSize - argument.excDirRva
         || argument.excDirSize % 12 != 0)) {
      log("MANUALMAP exception-directory-out-of-image rva=0x%lx size=0x%lx image=0x%lx\n",
         static_cast<unsigned long>(argument.excDirRva),
         static_cast<unsigned long>(argument.excDirSize),
         static_cast<unsigned long>(imageSize));
      return bail();
   }
   if (argument.crtEntryRva != 0
      && (argument.crtEntryRva >= imageSize
         || !rva_in_executable_section(ntv, argument.crtEntryRva))) {
      log("MANUALMAP crt-entry-out-of-image rva=0x%lx image=0x%lx\n",
         static_cast<unsigned long>(argument.crtEntryRva),
         static_cast<unsigned long>(imageSize));
      return bail();
   }
   // Without a registered exception table an unwind through the mapped image
   // faults inside the target, so the injector hands the entry ntdll's own
   // RtlAddFunctionTable plus the table address and entry count.
   argument.pdataFn = 0;
   argument.pdataTable = 0;
   argument.pdataCount = 0;
   {
      DWORD64 addTable = 0;
      if (argument.excDirRva != 0 && argument.excDirSize >= 12
         && remote_export_address(targetPid, L"ntdll.dll", "RtlAddFunctionTable", &addTable)) {
         argument.pdataFn = addTable;
         argument.pdataTable = reinterpret_cast<DWORD64>(remoteBase) + argument.excDirRva;
         argument.pdataCount = argument.excDirSize / 12;
      }
   }
   log("MANUALMAP pdata fn=0x%llx table=0x%llx count=%lu\n",
      static_cast<unsigned long long>(argument.pdataFn),
      static_cast<unsigned long long>(argument.pdataTable),
      static_cast<unsigned long>(argument.pdataCount));
   argument.eventHandle = 0;
   // ── bridge page ──────────────────────────────────────────────────────────
   // One ordinary RW page in the target, written by the client's own render
   // thread and read from here with ReadProcessMemory.  No section, no named
   // object, no handle and no thread lands inside the client: the payload's
   // only action is a store into memory it already owns.
   argument.bridgeBase = 0;
   argument.bridgeSize = 0;
   // Kept for the life of this process: the entry waits on it, and the timed
   // release below opens it so the delivery worker goes back to the client's
   // pool instead of being held forever.
   HANDLE releaseEvent = nullptr;
   if (start && g_bringUp) {
      auto *bridge = static_cast<std::uint8_t *>(VirtualAllocEx(process, nullptr,
         kBridgeBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
      if (bridge != nullptr) {
         argument.bridgeBase = reinterpret_cast<DWORD64>(bridge);
         argument.bridgeSize = kBridgeBytes;


         // The record mask key lives in the page itself, written once here
         // before the runtime reads it in publisher_set_bridge.
         const std::uint64_t bridgeKey = (GetTickCount64()
            ^ (static_cast<std::uint64_t>(targetPid) << 32)
            ^ reinterpret_cast<std::uint64_t>(bridge)) | 1;
         if (!write_remote(process, bridge + 0x3F0, &bridgeKey, sizeof(bridgeKey)))
            log("MANUALMAP bridge-key-write-failed\n");
         // Release valve: the entry holds the delivery thread in a wait on this
         // event instead of parking it, so the worker can go back to the client's
         // pool when the host tears down.  The name goes into the bridge because
         // the stub reads the page, not this process's table.
         {
            wchar_t releaseName[128]{};
            _snwprintf_s(releaseName, 128, _TRUNCATE,
               L"Local\\ps-release-%lu-%llu", static_cast<unsigned long>(targetPid),
               static_cast<unsigned long long>(GetTickCount64()));
            releaseEvent = CreateEventW(nullptr, TRUE, FALSE, releaseName);
            if (releaseEvent == nullptr) {
               log("MANUALMAP release-event-failed error=%lu\n", GetLastError());
            } else if (!write_remote(process, bridge + 0x900, releaseName,
                          sizeof(releaseName))) {
               log("MANUALMAP release-name-write-failed error=%lu\n", GetLastError());
            } else {
               log("MANUALMAP release event=%ls\n", releaseName);
            }
         }
         // The host is a different process: manual_map_bridge_address resolves the
         // page from this process's own table, which the external host never has.
         // Leaving the address here is what lets `external` read the record at all.
         if (!write_bridge_handoff(targetPid, reinterpret_cast<std::uintptr_t>(bridge),
                kBridgeBytes, 0))
            log("MANUALMAP bridge-handoff-write-failed\n");
         // The entry-patch switch has to be in the page before the stub's thread
         // exists: the stub reads it in run_init, and the later write in the
         // post-map block was losing that race (bench stage 78 = gate refused).
         {
            wchar_t stageText[8]{};
            const DWORD stageGot = GetEnvironmentVariableW(L"PRISMSHADE_BODY_STAGE",
               stageText, 8);
            const long stageSel = stageGot > 0 ? _wtol(stageText) : 0;
            if (stageSel == 23 || stageSel == 24) {
               // Default is the clone+cave route: not one byte of the client's code
               // is patched, which is the shape the reference external uses and the
               // only one that survives a section-integrity scan.  The prologue
               // route stays as an opt-in for comparing the two.
               DWORD64 wantInline = flag_file_present(L"prismshade-inline-om.flag") ? 1 : 0;
               if (!write_remote(process, bridge + ::psbridge::kBisectInlineOm, &wantInline,
                      sizeof(wantInline)))
                  log("MANUALMAP route early-write-failed\n");
               else
                  log("MANUALMAP route early-write inline=%llu\n",
                     static_cast<unsigned long long>(wantInline));
               // Bisect: build the trampoline but arm no debug register, so a
               // death after stage 61 is the Dr1 arm and nothing else.
               if (flag_file_present(L"prismshade-om-buildonly.flag")) {
                  DWORD64 buildOnly = 1;
                  if (!write_remote(process, bridge + 0x368, &buildOnly, sizeof(buildOnly)))
                     log("MANUALMAP om-buildonly-write-failed\n");
                  else
                     log("MANUALMAP om build-only: Dr1 will not be armed\n");
               }
               // Stop-early bisect: 1 = map and enter only, 2 = attach the context
               // and stop.  Written before dispatch, like the inline word.
               DWORD64 early = 0;
               if (flag_file_present(L"prismshade-stop-after-map.flag")) early = 1;
               else if (flag_file_present(L"prismshade-stop-after-attach.flag")) early = 2;
               else if (flag_file_present(L"prismshade-stop-after-publish.flag")) early = 3;
               else if (flag_file_present(L"prismshade-decode-only.flag")) early = 4;
               // Inline write-patch route: trampoline plus a five-byte jump in the
               // entry, and no debug register anywhere.  This is the mechanism the
               // Present hook already proves on this image, pointed at the OM
               // entry; the Dr1 arm it replaces is what ended the 16:55 client.
               if (flag_file_present(L"prismshade-om-patch.flag")) {
                  DWORD64 omPatch = 1;
                  if (!write_remote(process, bridge + 0x390, &omPatch, sizeof(omPatch)))
                     log("MANUALMAP om-patch-write-failed\n");
                  else
                     log("MANUALMAP om patch: entry will be patched, no Dr1\n");
               }
                // Window mode: the patch is restored on a clock (PRISMSHADE_RESTORE_MS),
                // the only shape that has ever survived the live client with a copy
                // in it (2 s window: real depth, alive 258 s).  A standing patch ended
                // the live session 1.8 s after the second relay landed (19:13 GUI run,
                // rip in a freed d3d11 page).  The word tells the stub two things:
                // hand over one site only (the clear), and let the clear detour run
                // the copy, because slot 9 is never patched in this shape.
                {
                   wchar_t restoreText[16]{};
                   if (GetEnvironmentVariableW(L"PRISMSHADE_RESTORE_MS",
                          restoreText, 16) > 0 && _wtoi(restoreText) > 0) {
                      DWORD64 windowMode = 1;
                      if (!write_remote(process, bridge + 0x3B8, &windowMode, sizeof(windowMode)))
                         log("MANUALMAP window-mode-write-failed\n");
                      else
                         log("MANUALMAP window mode: one site, restored on a clock\n");
                   }
                }
                // Bisect: stop right before the trampoline copy, so a survivor
                // proves the copy is the kill and a death puts it earlier.
                if (flag_file_present(L"prismshade-om-stop-before-copy.flag")) {
                   DWORD64 noCopy = 1;
                   if (!write_remote(process, bridge + 0x3B0, &noCopy, sizeof(noCopy)))
                      log("MANUALMAP om-stop-copy-write-failed\n");
                   else
                      log("MANUALMAP om patch: parked before the trampoline copy\n");
                }
                // Bisect: park the patch immediately before it flips the entry's
                // page, so a death with this flag up can only belong to the build.
                if (flag_file_present(L"prismshade-om-stop-before-write.flag")) {
                   DWORD64 parked = 1;
                   if (!write_remote(process, bridge + ::psbridge::kBisectParkBeforeWrite,
                         &parked, sizeof(parked)))
                      log("MANUALMAP om-stop-write-failed\n");
                   else
                      log("MANUALMAP om patch: parked before the page flip\n");
                }
               // No-trampoline route retired 19 Nov: the stub refuses it at stage 133
               // (zero records in every cell, fatal arm live).
               if (flag_file_present(L"prismshade-om-notrampoline.flag")) {
                  DWORD64 noTramp = 1;
                  if (!write_remote(process, bridge + ::psbridge::kBisectNoTrampoline,
                         &noTramp, sizeof(noTramp)))
                     log("MANUALMAP om-notrampoline-write-failed\n");
                  else
                     log("MANUALMAP om no-trampoline: retired, stub refuses with 133\n");
               }
               if (early != 0) {
                  // 4 is the decode-only park, which the stub reads from its own
                  // word; 1..3 are the stop points on the early-stop word.
                  const std::uintptr_t earlyAt = early == 4
                     ? ::psbridge::kBisectDecodePark : ::psbridge::kBisectEarlyStop;
                  if (!write_remote(process, bridge + earlyAt, &early, sizeof(early)))
                     log("MANUALMAP stop-early-write-failed\n");
                  else if (early == 1)
                     log("MANUALMAP stop-early=map: the stub will not touch the client\n");
                  else if (early == 2)
                     log("MANUALMAP stop-early=attach: the stub stops after the context\n");
                  else if (early == 3)
                     log("MANUALMAP stop-early=publish: the stub stops before the entry patch\n");
                  else
                     log("MANUALMAP stop-early=decode: the prologue is read, nothing copied\n");
               }
            }
         }
         log("MANUALMAP bridge=%p size=%lu\n", bridge, static_cast<unsigned long>(kBridgeBytes));
      } else {
         log("MANUALMAP bridge-alloc-failed error=%lu\n", GetLastError());
      }
   }
   // The trampoline page needs the resolved Present address, so it is allocated
   // after the hook-target resolution below.
   argument.trampolineBase = 0;
   argument.trampolineSize = 0;
   argument.swapchainObject = 0;
   argument.contextObject = 0;
   argument.contextCount = 0;
   // Explicit, not just zero-initialised: the stub reads this straight out of the
   // arg page, and a host built before the field existed left the stub reading
   // whatever occupied those bytes - which is exactly how the 21:12 run reached
   // stage 4 with the gate nominally off and died on the vtable write.
   // The client's chain is owned by the kit's PrismShade dxgi proxy, and swapping
   // a table PrismShade already swapped is the one thing that has crashed the
   // client.  Delivery (map + no touch) stays the default; the sampling route
   // is opt-in until it is proven against a live PrismShade chain.
   argument.patchSwapchain = 0;
   // The reference scores depth candidates on every frame boundary.  The sky
   // cluster is an optimisation, not the policy, so this is on unless an
   // operator turns it off.
   argument.sampleOnPresent = 1;
   {
      wchar_t sampleText[8]{};
      const DWORD sampleGot = GetEnvironmentVariableW(L"PRISMSHADE_SAMPLE_ON_PRESENT",
         sampleText, 8);
      if (sampleGot > 0 && sampleGot < 8 && sampleText[0] >= L'0' && sampleText[0] <= L'1')
         argument.sampleOnPresent = static_cast<DWORD>(sampleText[0] - L'0');
   }
   {
      // Runtime switch so one binary can prove the delivery (default, touches
      // nothing of the client's) and then exercise the hooks without a rebuild.
      wchar_t patchText[8]{};
      const DWORD patchGot = GetEnvironmentVariableW(L"PRISMSHADE_PATCH_SWAPCHAIN",
         patchText, 8);
      if (patchGot > 0 && patchGot < 8 && patchText[0] >= L'0' && patchText[0] <= L'1')
         argument.patchSwapchain = static_cast<DWORD>(patchText[0] - L'0');
   }

   // Direct-syscall stub for the runtime.  The guard kills the process on the
   // first ntdll call made from injected code (measured: a VirtualQuery at
   // stage 400 never returned), so the runtime issues its own syscall instead.
   argument.bringUp = g_bringUp ? 1U : 0U;
   // Bisect switch, read here because the target cannot walk its environment.
   // Present only.  The context's Draw slots cannot be translated from this
   // process: the kit's PrismShade dxgi is what this process loads, so the probe's
   // context vtable entries all belong to PrismShade and MinHook rejects them as
   // not executable (observed: entry result 107 = 100 + MH_ERROR_NOT_EXECUTABLE).
   // Depth is sampled from the render targets bound at Present instead, which
   // needs no Draw hook at all.
   argument.hookLimit = 1;
   {
      wchar_t limitText[16]{};
      const DWORD limitGot = GetEnvironmentVariableW(L"PRISMSHADE_HOOK_LIMIT", limitText, 16);
      if (limitGot > 0 && limitGot < 16 && limitText[0] >= L'0' && limitText[0] <= L'5')
         argument.hookLimit = static_cast<DWORD>(limitText[0] - L'0');
   }
   argument.stopStage = 0;
   {
      wchar_t stopText[16]{};
      const DWORD stopGot = GetEnvironmentVariableW(L"PRISMSHADE_STOP_STAGE", stopText, 16);
      if (stopGot > 0 && stopGot < 16 && stopText[0] >= L'0' && stopText[0] <= L'9')
         argument.stopStage = static_cast<DWORD>(stopText[0] - L'0');
   }
   argument.bodyStage = 4;
   {
      wchar_t bodyText[16]{};
      const DWORD bodyGot = GetEnvironmentVariableW(L"PRISMSHADE_BODY_STAGE", bodyText, 16);
      // 9 is the stub's dry run: decode and range-check the patch, write nothing.
      // 1..24, not 1..15.  The upper bound was written when the body stages
      // stopped at 9, and it silently discarded every external stage: 24 became
      // 4, the stub's sampling gate (`>= 23 && <= 24`) never opened, and the
      // 06:53 run counted om33=39986 with samples=0 and ok=0 for the whole
      // session.  The launcher has been asking for 24 all along.
      if (bodyGot > 0 && bodyGot <= 24 && bodyText[0] >= L'1' && bodyText[0] <= L'9')
         // The whole string, not its first digit: mode 18 was arriving as 1 and
         // the stub silently fell through to the inline path.
         argument.bodyStage = static_cast<DWORD>(_wtoi(bodyText));
   }
   argument.ntStub = 0;
   {
      void *ntStubSources[5]{};
      const std::size_t ntStubCount = nt::memory_stub_table(ntStubSources, 5);
      if (ntStubCount == 5 && privateData != nullptr) {
         auto *ntStubTarget = privateData + 0x1000;
         bool written = true;
         for (std::size_t i = 0; i < ntStubCount && written; ++i) {
             // Each stub is 16 bytes; the runtime addresses them by index.
            written = write_remote(process, ntStubTarget + i * 16, ntStubSources[i], 16);
         }
         // The page sits executable-read at rest: an RWX page standing in the
         // client is the tripwire the guard's walk answers with a frozen
         // renderer (~40 s in, the 19:5x live runs).  The stubs are written
         // once and only executed afterwards.
         if (written && protect_remote(process, ntStubTarget, 0x1000, PAGE_EXECUTE_READWRITE)
             && protect_remote(process, ntStubTarget, 0x1000, PAGE_EXECUTE_READ)) {
            argument.ntStub = reinterpret_cast<DWORD64>(ntStubTarget);
         }
      }
      log("MANUALMAP nt-stub delivered=%u address=0x%llx\n",
         argument.ntStub != 0 ? 1U : 0U, static_cast<unsigned long long>(argument.ntStub));
   }

   // Hook targets are delivered from here, not probed in the target: the probe
   // creates a D3D11 device, and this entry runs on a thread we hijacked and
   // re-stacked, where device creation faults inside d3d11.dll.  Every address
   // is re-based onto the target's own copy of the owning module
   // (local address - local module base + remote module base), so the vtable
   // layout only has to match, which it does for the same system DLLs.  If any
   // of the five fails to resolve the whole set is cleared, so the runtime never
   // hooks Present from one build and Draw from another.
   constexpr bool kDeliverRemoteHookTargets = true;
   bool hookTargetsResolved = false;
   for (auto &target : argument.hookTargets) target = 0;
   if (kDeliverRemoteHookTargets) {
      hookTargetsResolved = resolve_remote_hook_targets(targetPid, argument.hookTargets);
      if (!hookTargetsResolved) {
         // A half-resolved set would hook Present in one module and Draw in a
         // different build of it.  Clear the whole array so the runtime falls
         // back to its own probe as one unit.
         for (auto &target : argument.hookTargets) target = 0;
      }
   }
   log("MANUALMAP hook-targets delivered=%u resolved=%u present=0x%llx draw=0x%llx drawidx=0x%llx\n",
      kDeliverRemoteHookTargets ? 1U : 0U, hookTargetsResolved ? 1U : 0U,
      static_cast<unsigned long long>(argument.hookTargets[0]),
      static_cast<unsigned long long>(argument.hookTargets[1]),
      static_cast<unsigned long long>(argument.hookTargets[2]));
   // Offsets from `prismshade-injector.exe dump`.  Nothing is taken from the
   // file unless the running client matches the recorded build, so a stale dump
   // is refused instead of applied to a build whose layout moved.
   OffsetDump loadedOffsets{};
   bool offsetsActive = false;
   {
      wchar_t offsetsPath[MAX_PATH * 2]{};
      const DWORD offsetsLength = GetEnvironmentVariableW(L"PRISMSHADE_OFFSETS",
         offsetsPath, MAX_PATH * 2);
      if (offsetsLength > 0 && offsetsLength < MAX_PATH * 2) {
         std::wstring offsetsError;
         if (load_offsets(std::filesystem::path(offsetsPath), &loadedOffsets, &offsetsError)) {
            if (!offsets_complete(loadedOffsets)) {
               log("MANUALMAP offsets rejected incomplete\n");
            } else if (!offsets_match_build(loadedOffsets, targetPid)) {
               log("MANUALMAP offsets rejected build-mismatch\n");
            } else {
               offsetsActive = true;
            }
            log("MANUALMAP offsets loaded=1 build-match=%u om-forward-rva=0x%llx visual-engine-rva=0x%llx\n",
               offsetsActive ? 1U : 0U,
               static_cast<unsigned long long>(loadedOffsets.omForwardRva),
               static_cast<unsigned long long>(loadedOffsets.visualEngineRva));
         } else {
            log("MANUALMAP offsets loaded=0 error=%ls\n", offsetsError.c_str());
         }
      }
   }
   if (offsetsActive && argument.bridgeBase != 0) {
      const std::uint64_t visualEngineRva = loadedOffsets.visualEngineRva;
      const std::uint64_t visualEngineViewMatrix = loadedOffsets.visualEngineViewMatrix;
      if (write_remote(process,
             reinterpret_cast<void *>(static_cast<std::uintptr_t>(argument.bridgeBase)
                + ::psbridge::kVisualEngineRva),
             &visualEngineRva, sizeof(visualEngineRva))
          && write_remote(process,
             reinterpret_cast<void *>(static_cast<std::uintptr_t>(argument.bridgeBase)
                + ::psbridge::kVisualEngineViewMatrix),
             &visualEngineViewMatrix, sizeof(visualEngineViewMatrix))) {
         log("MANUALMAP visual-engine-rva delivered=0x%llx view-matrix=0x%llx\n",
            static_cast<unsigned long long>(visualEngineRva),
            static_cast<unsigned long long>(visualEngineViewMatrix));
      }
   }
   // ── trampoline page ──────────────────────────────────────────────────────
   // The atomic Present patch jumps through a trampoline that has to sit within
   // rel32 range of dxgi.  Allocation bases are 64 KB aligned, so walk outward
   // from Present in aligned steps and keep the first page the target accepts.
   // Not gated on bringUp: every start that hooks Present needs this page, and
   // the self-tests map into a host of ours where bringUp stays off.  Without it
   // the runtime falls back to an in-target allocation that fails, and start
   // returns 102 (atomic present hook: no trampoline).
   // Feed mode: the detour publishes from inside, the host completes only the
   // trampoline and the jump.  No swapchain scan, no pre-emptive protect, and the
   // trampoline is an absolute-jump page so nothing has to sit near dxgi.
   const bool feedOnly = env_flag(L"PRISMSHADE_FEED_ONLY");
   if (start && argument.hookTargets[0] != 0) {
      const DWORD64 present = argument.hookTargets[0];
      const DWORD64 anchor = present & ~static_cast<DWORD64>(0xFFFF);
      // The OM entry patch takes an absolute jump, so its trampoline needs no
      // proximity to dxgi at all.  The walk below exists only for Present's
      // five-byte rel32 form.  Worse, a page placed against dxgi's image base is
      // the one every live run has died writing a prologue into - see the note in
      // build_call_trampoline - so the absolute route asks for an ordinary
      // allocation with no address hint and takes whatever the target hands back.
      const bool absoluteOnly = feedOnly
         || ((argument.bodyStage == 23 || argument.bodyStage == 24)
             && flag_file_present(L"prismshade-om-patch.flag"));
      if (absoluteOnly) {
         // Writable only.  The runtime fills this page and then promotes it to
         // execute-read itself, so a fresh RWX allocation never exists inside a
         // guarded client.  That allocation shape is the one thing every death on
         // the OM route has in common with the bench, where it is harmless.
         // 0x8000, not 0x10000.  Hyperion's YARA pass walks executable
         // allocations with a 0xA000 (40960 byte) floor, so a 64 KiB page is
         // scanned and a 32 KiB one is not.  The relay needs 128 bytes per patch
         // and three patches total, so this page is still mostly room.
         auto *page = static_cast<std::uint8_t *>(VirtualAllocEx(process, nullptr, 0x8000,
            MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
         if (page != nullptr) {
            argument.trampolineBase = reinterpret_cast<DWORD64>(page);
            argument.trampolineSize = 0x8000;
         }
      }
      for (DWORD64 step = 0x10000; step < 0x40000000ULL && argument.trampolineBase == 0;
           step += 0x10000) {
         for (int direction = 0; direction < 2 && argument.trampolineBase == 0; ++direction) {
            const DWORD64 candidate = direction == 0 ? anchor + step : anchor - step;
            // Read-write, never RWX at rest.  The trampoline page used to sit
            // executable-and-writable for the whole session, which the live
            // client's guard read as a standing tripwire - the ~40 s renderer
            // freeze with nothing else left standing.  The host flips the
            // protection around each write it makes and restores it, so the
            // page only ever needs to be writable, not executable at rest.
            auto *page = static_cast<std::uint8_t *>(VirtualAllocEx(process,
               reinterpret_cast<void *>(static_cast<std::uintptr_t>(candidate)), 0x8000,
               MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (page == nullptr) continue;
            const DWORD64 placed = reinterpret_cast<DWORD64>(page);
            const DWORD64 distance = placed > present ? placed - present : present - placed;
            if (distance >= 0x40000000ULL) {
               VirtualFreeEx(process, page, 0, MEM_RELEASE);
               continue;
            }
            argument.trampolineBase = placed;
            argument.trampolineSize = 0x10000;
         }
      }
      log("MANUALMAP trampoline=0x%llx size=%lu\n",
         static_cast<unsigned long long>(argument.trampolineBase),
         static_cast<unsigned long>(argument.trampolineSize));
      // The inline detour writes five bytes into a code page of the client's
      // own image, and the page is flipped here rather than from inside.  In feed
      // mode the relay completion does its own protect around the twelve bytes it
      // writes, so this pre-emptive flip is skipped: it is a second protection
      // change on a watched code page for nothing.
      if (!feedOnly)
         make_code_writable(process, static_cast<DWORD64>(present), "present-page");
   }
   // External probe for the vtable-swap route.  Read-only; the client keeps
   // rendering and nothing of ours is mapped when this runs.
   if (!feedOnly) {
      const std::uintptr_t dxgiBase = remote_module_base(targetPid, L"dxgi.dll");
      DWORD64 dxgiSpan = 0x1000000;
      std::uint8_t dosHeader[0x40]{};
      std::uint8_t ntHeaders[0x200]{};
      SIZE_T gotDos = 0;
      if (dxgiBase != 0
          && ReadProcessMemory(process, reinterpret_cast<LPCVOID>(dxgiBase),
             dosHeader, sizeof(dosHeader), &gotDos)
          && gotDos == sizeof(dosHeader)) {
         const LONG e_lfanew = *reinterpret_cast<const LONG *>(dosHeader + 0x3C);
         SIZE_T gotNt = 0;
         if (e_lfanew > 0
             && ReadProcessMemory(process,
                reinterpret_cast<LPCVOID>(dxgiBase + static_cast<std::uintptr_t>(e_lfanew)),
                ntHeaders, sizeof(ntHeaders), &gotNt)
             && gotNt == sizeof(ntHeaders)) {
            const DWORD sizeOfImage = *reinterpret_cast<const DWORD *>(ntHeaders + 0x50);
            if (sizeOfImage > 0x10000) dxgiSpan = sizeOfImage;
         }
      }
      DWORD64 swapchainHits[8]{};
      DWORD64 slotHits[8]{};
      DWORD64 refHits[8]{};
      log("MANUALMAP swapchain-targets present=0x%llx draw=0x%llx dxgi=0x%llx\n",
         static_cast<unsigned long long>(argument.hookTargets[0]),
         static_cast<unsigned long long>(argument.hookTargets[1]),
         static_cast<unsigned long long>(dxgiBase));
      std::size_t hitCount = scan_swapchain_for_present(process, argument.hookTargets[0],
         swapchainHits, slotHits, refHits, 8);
      if (hitCount == 0)
         hitCount = scan_swapchain_candidates(process,
            static_cast<DWORD64>(dxgiBase), dxgiSpan, argument.hookTargets[0],
            swapchainHits, slotHits, refHits, 8);
      log("MANUALMAP swapchain-scan hits=%zu dxgi=0x%llx span=%llu\n", hitCount,
         static_cast<unsigned long long>(dxgiBase),
         static_cast<unsigned long long>(dxgiSpan));
      log("MANUALMAP swapchain-scan detail tables=%zu slots=%zu matched=%zu\n",
         g_scanTables, g_scanSlots, g_scanMatched);
      for (std::size_t i = 0; i < hitCount; ++i)
         log("MANUALMAP swapchain-candidate[%zu]=0x%llx slot8=0x%llx ref=%llu\n", i,
            static_cast<unsigned long long>(swapchainHits[i]),
            static_cast<unsigned long long>(slotHits[i]),
            static_cast<unsigned long long>(refHits[i]));
      g_candidateCount = 0;
      for (std::size_t i = 0; i < hitCount && i < 8; ++i)
         g_candidateObjects[g_candidateCount++] = swapchainHits[i];
      // Only the swapchain's own table points slot 8 at dxgi!Present; the others
      // are lookalike methods whose bytes happen to start the same way.
      std::size_t chosen = hitCount;
      for (std::size_t i = 0; i < hitCount; ++i)
         if (slotHits[i] == argument.hookTargets[0]) { chosen = i; break; }
      // A failed local probe leaves hookTargets[0] at zero, and then nothing
      // can ever match Present: that run chose index 2 with object 0x0 and
      // the stub refused it at stage 3 with 1168.  The scan still knows
      // which table is a swapchain, because its slot 8 lands inside dxgi's
      // own image where no lookalike table points.  Adopt that entry as
      // Present so the route completes instead of dying on a silent probe.
      if (chosen == hitCount && argument.hookTargets[0] == 0 && dxgiBase != 0) {
         for (std::size_t i = 0; i < hitCount; ++i) {
            const DWORD64 slot = slotHits[i];
            if (slot >= static_cast<DWORD64>(dxgiBase)
                && slot < static_cast<DWORD64>(dxgiBase) + dxgiSpan) {
               chosen = i;
               argument.hookTargets[0] = slot;
               log("MANUALMAP present-from-candidate slot=0x%llx\n",
                  static_cast<unsigned long long>(slot));
               break;
            }
         }
      }
      wchar_t indexText[8]{};
      if (GetEnvironmentVariableW(L"PRISMSHADE_SWAPCHAIN_INDEX", indexText, 8) > 0
          && indexText[0] >= L'0' && indexText[0] < L'0' + 8)
         chosen = static_cast<std::size_t>(indexText[0] - L'0');
      argument.swapchainObject = chosen < hitCount ? swapchainHits[chosen] : 0;
      if (argument.swapchainObject == 0 && g_chainObject != 0) {
         argument.swapchainObject = g_chainObject;
         log("MANUALMAP swapchain-from-chain object=0x%llx\n",
            static_cast<unsigned long long>(g_chainObject));
      }
      log("MANUALMAP swapchain-chosen index=%zu object=0x%llx\n", chosen,
         static_cast<unsigned long long>(argument.swapchainObject));
      // The chain calls whatever its slot 8 holds, and that is the entry the stub
      // patches - not necessarily the export resolved above.  Leaving that page
      // read-only is what the stub refused at stage 63 with protection 0x80.
      // One page per session.  The doc's patch budget is one site per window;
      // two protection flips is the fastest death in the log (11.1 s against the
      // documented 115 s), so the second page is opt-in only.
      if (chosen < hitCount && GetEnvironmentVariableW(L"PRISMSHADE_CHAIN_PAGE", nullptr, 0) != 0) {
         make_code_writable(process, slotHits[chosen], "chain-present-page");
      }
      // The scan only sees a table whose Present slot lands in dxgi, and on a
      // hidden or freshly presented swapchain that table is not always present.
      // An operator who already knows the object - from an offset dump, or from
      // a bench target that names it - supplies it here and skips the scan.
      wchar_t objectText[32]{};
      if (GetEnvironmentVariableW(L"PRISMSHADE_SWAPCHAIN_OBJECT", objectText, 32) > 0
          && objectText[0] != L'\0') {
         const DWORD64 supplied = static_cast<DWORD64>(_wcstoui64(objectText, nullptr, 16));
         if (supplied != 0) {
            argument.swapchainObject = supplied;
            log("MANUALMAP swapchain-supplied object=0x%llx\n",
               static_cast<unsigned long long>(supplied));
         }
      }
   }
   // Context probe: the immediate context is the other place a depth render
   // target is set, so it is the last useful interception surface.
   {
      wchar_t contextMode[8]{};
      if (GetEnvironmentVariableW(L"PRISMSHADE_CONTEXT_SPY", contextMode, 8) > 0
          && argument.hookTargets[1] != 0 && argument.hookTargets[2] != 0) {
         const std::uintptr_t d3d11Base = remote_module_base(targetPid, L"d3d11.dll");
         if (d3d11Base == 0) {
            log("MANUALMAP context-scan module-missing\n");
         } else {
            const DWORD64 span = remote_image_size(process,
               static_cast<DWORD64>(d3d11Base), 0x2000000);
            DWORD64 objects[8]{};
            const std::size_t found = scan_vtable_fingerprint(process,
               static_cast<DWORD64>(d3d11Base), span, argument.hookTargets[1],
               argument.hookTargets[2], objects, 8);
            log("MANUALMAP context-scan found=%zu\n", found);
            if (found > 0) {
               DWORD64 table = 0;
               SIZE_T got = 0;
               if (ReadProcessMemory(process,
                      reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(objects[0])),
                      &table, sizeof(table), &got) && got == sizeof(table)) {
                  const int mode = (contextMode[0] >= L'0' && contextMode[0] <= L'3')
                     ? (contextMode[0] - L'0') : 1;
                  log("MANUALMAP context-spy object=0x%llx table=0x%llx mode=%d\n",
                     static_cast<unsigned long long>(objects[0]),
                     static_cast<unsigned long long>(table), mode);
                  if (mode == 3)
                     context_spy_all(process, objects, found, 20);
                  else
                     wrapper_spy(process, objects[0], table, 20, mode);
               }
            }
         }
         return false;
      }
   }
   // Measurement pass: no mapping, and the table swap is restored afterwards.
   {
      wchar_t spy[8]{};
      if (GetEnvironmentVariableW(L"PRISMSHADE_WRAPPER_SPY", spy, 8) > 0
          && argument.swapchainObject != 0) {
         const std::uintptr_t gameBase = remote_module_base(targetPid, L"RobloxPlayerBeta.dll");
         if (gameBase == 0) {
            log("MANUALMAP spy game-module-missing\n");
         } else {
            const DWORD64 gameSpan = remote_image_size(process,
               static_cast<DWORD64>(gameBase), 0x10000000);
            WrapperHit hits[12]{};
            const std::size_t count = scan_swapchain_references(process,
               argument.swapchainObject, static_cast<DWORD64>(gameBase), gameSpan, hits, 12);
            // The wrapper's table lives in the client image, which is
            // RobloxPlayerBeta.exe -- not the same module as the .dll that
            // remote_module_base resolves by name.
            ModuleRange ranges[192]{};
            const std::size_t moduleCount = module_ranges(targetPid, ranges, 192);
            // A real method table is 16-aligned and most of its slots point
            // back into the module that owns them; junk that merely lands in
            // image space scores near zero.
            DWORD64 wrapper = 0;
            DWORD64 wrapperTable = 0;
            const wchar_t *wrapperOwner = L"?";
            DWORD64 wrapperOffset = 0;
            int bestScore = 0;
            for (std::size_t i = 0; i < count; ++i) {
               if ((hits[i].table & 0xF) != 0) continue;
               DWORD64 owned = 0;
               const wchar_t *owner = module_of(ranges, moduleCount, hits[i].table, &owned);
               if (!name_starts_with(owner, L"RobloxPlayerBeta")) continue;
               std::uint64_t slots[24]{};
               SIZE_T got = 0;
               if (!ReadProcessMemory(process,
                      reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(hits[i].table)),
                      slots, sizeof(slots), &got) || got != sizeof(slots)) continue;
               int score = 0;
               for (std::size_t s = 0; s < 24; ++s) {
                  DWORD64 slotOffset = 0;
                  if (slots[s] != 0
                      && module_of(ranges, moduleCount, slots[s], &slotOffset) == owner)
                     ++score;
               }
               if (score < 8 || score <= bestScore) continue;
               bestScore = score;
               wrapper = hits[i].base;
               wrapperTable = hits[i].table;
               wrapperOwner = owner;
               wrapperOffset = owned;
            }
            if (wrapper != 0)
               log("MANUALMAP spy picked wrapper=0x%llx table=0x%llx owner=%ls+0x%llx score=%d\n",
                  static_cast<unsigned long long>(wrapper),
                  static_cast<unsigned long long>(wrapperTable), wrapperOwner,
                  static_cast<unsigned long long>(wrapperOffset), bestScore);
            if (wrapper == 0) {
               log("MANUALMAP spy no-game-wrapper hits=%zu\n", count);
            } else {
               const int mode = (spy[0] >= L'0' && spy[0] <= L'2') ? (spy[0] - L'0') : 2;
               wrapper_spy(process, wrapper, wrapperTable, 20, mode);
            }
         }
         return false;
      }
   }
   // Read-only wrapper recon: no mapping, no hook, the client keeps running.
   {
      wchar_t wrapperScan[8]{};
      if (GetEnvironmentVariableW(L"PRISMSHADE_WRAPPER_SCAN", wrapperScan, 8) > 0
          && argument.swapchainObject != 0) {
         const std::uintptr_t gameBase = remote_module_base(targetPid, L"RobloxPlayerBeta.dll");
         if (gameBase == 0) {
            log("MANUALMAP wrapper-scan game-module-missing\n");
         } else {
            const DWORD64 gameSpan = remote_image_size(process,
               static_cast<DWORD64>(gameBase), 0x10000000);
            WrapperHit hits[12]{};
            const std::size_t count = scan_swapchain_references(process,
               argument.swapchainObject, static_cast<DWORD64>(gameBase), gameSpan, hits, 12);
            log("MANUALMAP wrapper-scan hits=%zu\n", count);
            ModuleRange ranges[192]{};
            const std::size_t moduleCount = module_ranges(targetPid, ranges, 192);
            const bool dumpSlots = wrapperScan[0] == L'2';
            for (std::size_t i = 0; i < count; ++i) {
               DWORD64 owned = 0;
               const wchar_t *owner = module_of(ranges, moduleCount, hits[i].table, &owned);
               log("MANUALMAP wrapper-candidate[%zu] base=0x%llx table=0x%llx offset=0x%llx owner=%ls+0x%llx\n",
                  i, static_cast<unsigned long long>(hits[i].base),
                  static_cast<unsigned long long>(hits[i].table),
                  static_cast<unsigned long long>(hits[i].offset), owner,
                  static_cast<unsigned long long>(owned));
               if (!dumpSlots) continue;
               for (std::size_t slot = 0; slot < 24; slot += 6) {
                  DWORD64 entry[6]{};
                  SIZE_T got = 0;
                  if (!ReadProcessMemory(process,
                         reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(hits[i].table + slot * 8)),
                         entry, sizeof(entry), &got) || got != sizeof(entry)) break;
                  char line[512]{};
                  int used = std::snprintf(line, sizeof(line), "MANUALMAP   slots[%zu..%zu]", slot, slot + 5);
                  for (std::size_t s = 0; s < 6 && used > 0 && static_cast<std::size_t>(used) < sizeof(line); ++s) {
                     DWORD64 slotOffset = 0;
                     const wchar_t *slotOwner = module_of(ranges, moduleCount, entry[s], &slotOffset);
                     used += std::snprintf(line + used, sizeof(line) - static_cast<std::size_t>(used),
                        " %zu:%ls+0x%llx", slot + s, slotOwner,
                        static_cast<unsigned long long>(slotOffset));
                  }
                  log("%s\n", line);
               }
            }
         }
         log("MANUALMAP wrapper-scan stop\n");
         return false;
      }
   }
   {
      wchar_t scanOnly[8]{};
      if (GetEnvironmentVariableW(L"PRISMSHADE_SCAN_ONLY", scanOnly, 8) > 0) {
         log("MANUALMAP scan-only stop\n");
         return false;
      }
   }
   argument.factoryTarget = 0;
   {
      DWORD64 factoryTarget = 0;
      if (remote_export_address(targetPid, L"dxgi.dll",
             PS_OBF("CreateDXGIFactory1").c_str(), &factoryTarget))
         argument.factoryTarget = factoryTarget;
   }
   log("MANUALMAP factory-target address=0x%llx\n",
      static_cast<unsigned long long>(argument.factoryTarget));

   if (!protect_remote(process, dataPage, kDataPage, PAGE_READWRITE)) {
      log("MANUALMAP data-protect-failed error=%lu\n", GetLastError());
      return bail();
   }
   // The entry this image exports takes no parameter on the dispatch path, so the
   // argument address also goes to a file beside the handoff.  The runtime reads
   // it the same way it reads the swapchain: by pid, before it touches anything.
   if (!write_maparg_handoff(targetPid,
          reinterpret_cast<std::uintptr_t>(payload)))
      log("MANUALMAP maparg-handoff-write-failed\n");
   // Feed mode needs the live swapchain object too: the vtable route reaches the
   // device through it, and the scan that would have found it lives in the
   // non-feed branch above.
   if (feedOnly && argument.swapchainObject == 0) {
      DWORD64 chain = 0;
      const DWORD64 presentSlot = discover_remote_present(process, targetPid, &chain);
      if (chain != 0 && presentSlot != 0) {
         argument.swapchainObject = chain;
         log("MANUALMAP feed-swapchain object=0x%llxXX",
            static_cast<unsigned long long>(chain));
      }
   }
   // Feed mode: the mid-frame entry is d3d11's OMSetRenderTargets.  The host's own
   // device supplies the vtable slot, the module build supplies the rest, and the
   // record is seeded here so the image only has to decode the prologue - a device
   // created inside the client deadlocks its entry.
   // Seeded on every bridged map, not only the feed route: the clear entry is the
   // one call this client hands a depth view to, and a session that skipped this
   // logged clear-entry-missing and published no frame at all.
   if (argument.bridgeBase != 0) {
      std::uint64_t omEntry = 0;
      std::uint64_t omUavEntry = 0;
      std::uint64_t clearEntry = 0;
      HMODULE localD3d11 = LoadLibraryW(PS_OBF_WIDE("d3d11.dll").c_str());
      if (localD3d11 != nullptr) {
         using CreateDevice_t = HRESULT (WINAPI *)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE,
            UINT, const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **,
            D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
         const auto createDevice = reinterpret_cast<CreateDevice_t>(
            GetProcAddress(localD3d11, PS_OBF("D3D11CreateDevice").c_str()));
         ID3D11Device *device = nullptr;
         ID3D11DeviceContext *context = nullptr;
         D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
         if (createDevice != nullptr
             && SUCCEEDED(createDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                   nullptr, 0, D3D11_SDK_VERSION, &device, &level, &context))
             && context != nullptr) {
            void **table = *reinterpret_cast<void ***>(context);
            const DWORD64 slot = table != nullptr
               ? reinterpret_cast<DWORD64>(table[33]) : 0;
            const DWORD64 slotUav = table != nullptr
               ? reinterpret_cast<DWORD64>(table[34]) : 0;
            const DWORD64 slotClear = table != nullptr
               ? reinterpret_cast<DWORD64>(table[53]) : 0;
            const DWORD64 localBase = reinterpret_cast<DWORD64>(localD3d11);
            const DWORD64 clientD3d11 = remote_module_base(targetPid, L"d3d11.dll");
            if (slot > localBase && clientD3d11 != 0)
               omEntry = clientD3d11 + (slot - localBase);
            if (slotUav > localBase && clientD3d11 != 0)
               omUavEntry = clientD3d11 + (slotUav - localBase);
            if (slotClear > localBase && clientD3d11 != 0)
               clearEntry = clientD3d11 + (slotClear - localBase);
            context->Release();
            device->Release();
         }
      }
      BridgeRelayImage seeded{};
      seeded.sequence = 1;
      seeded.entry = omEntry;
      if (omEntry != 0)
         write_remote(process, reinterpret_cast<void *>(
            static_cast<std::uintptr_t>(argument.bridgeBase) + BridgeRelay2Offset),
            &seeded, sizeof(seeded));
      BridgeRelayImage seededUav{};
      seededUav.sequence = 1;
      seededUav.entry = omUavEntry;
      if (omUavEntry != 0)
         write_remote(process, reinterpret_cast<void *>(
            static_cast<std::uintptr_t>(argument.bridgeBase) + BridgeRelayOffset),
            &seededUav, sizeof(seededUav));
      // The clear entry is the one this client hands a depth view to.  Its record
      // has to exist before dispatch or the image has nothing to decode.
      BridgeRelayImage seededClear{};
      seededClear.sequence = 1;
      seededClear.entry = clearEntry;
      gClearSlot = static_cast<DWORD64>(clearEntry);
      if (clearEntry != 0)
         write_remote(process, reinterpret_cast<void *>(
            static_cast<std::uintptr_t>(argument.bridgeBase) + BridgeClearOffset),
            &seededClear, sizeof(seededClear));
      log("MANUALMAP om entry=0x%llx clear=0x%llx seeded=%u/%u\n",
         static_cast<unsigned long long>(omEntry),
         static_cast<unsigned long long>(clearEntry),
         omEntry != 0 ? 1U : 0U, clearEntry != 0 ? 1U : 0U);
      // Hand the producer a context object: walking COM for it inside the
      // client is what ends a session in seconds.
      {
         // The scan reads gigabytes of the client's heap.  It is off by default: the
         // sessions that ran it died young even with nothing installed.
         wchar_t scanMode[8]{};
         const bool wantScan = GetEnvironmentVariableW(L"PRISMSHADE_SCAN_CONTEXT", scanMode, 8) > 0;
         const DWORD64 clientD3d11 = wantScan
            ? remote_module_base(targetPid, L"d3d11.dll") : 0;
         if (clientD3d11 != 0) {
            argument.contextCount = static_cast<DWORD>(scan_context_objects(process,
               // Slot 53 alone identifies a context table; requiring the OM slot as
               // well dropped every real context on this build.
               clientD3d11, 0x200000,
               static_cast<DWORD64>(argument.hookTargets[1]),
               clearEntry, argument.contextObjects, 8));
            argument.contextObject = argument.contextCount > 0
               ? argument.contextObjects[0] : 0;
            log("MANUALMAP context-supplied=0x%llx\n",
               static_cast<unsigned long long>(argument.contextObject));
         }
      }
   }
   if (!write_remote(process, payload, &argument, sizeof(argument))) {
      log("MANUALMAP payload-write-failed error=%lu\n", GetLastError());
      return bail();
   }
   const RemoteControl controlZero{};
   if (!write_remote(process, control, &controlZero, sizeof(controlZero))) {
      log("MANUALMAP control-write-failed error=%lu\n", GetLastError());
      return bail();
   }
    // Logged so a post-mortem dump can be searched for this page: the control
    // words are the only record of what the delivery worker finished.
    log("MANUALMAP private-data payload=0x%llx control=0x%llx\n",
       static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(payload)),
       static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(control)));

   // Stub:
   //   mov rcx, payload          ; argument, immune to syscall-return RCX
   //   mov rax, entry            ; manual-map entry export
   //   mov rbx, control          ; non-volatile scratch
   //   mov dword [rbx], 1        ; started
   //   call rax                  ; run it with a real return address
   //   mov rbx, control
   //   mov [rbx+4], eax          ; entry return value
   //   mov dword [rbx+8], 1      ; done
   //   jmp $                     ; park until the injector restores the context
   //
   // The result is published here rather than left in RAX: reading RAX costs a
   // suspend/GetContext round trip on a live thread, and the poll already has
   // the value in hand by the time the entry is finished.
   std::uint8_t stubBytes[64] = {
      0x53,                                          // 0  push rbx
      0x48, 0xB9, 0, 0, 0, 0, 0, 0, 0, 0,           // 1  mov rcx, imm64 (payload)
      0x48, 0xBB, 0, 0, 0, 0, 0, 0, 0, 0,           // 11 mov rbx, imm64 (control)
      0xC7, 0x03, 0x01, 0x00, 0x00, 0x00,           // 21 mov dword [rbx], 1 (started)
      0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,           // 27 mov rax, imm64 (entry)
      0xC7, 0x43, 0x0C, 0x03, 0x00, 0x00, 0x00,     // 37 mov dword [rbx+0Ch], 3 (calling)
      0xFF, 0xD0,                                    // 44 call rax
      0x89, 0x43, 0x04,                              // 46 mov [rbx+4], eax (result)
      0xC7, 0x43, 0x08, 0x01, 0x00, 0x00, 0x00,     // 49 mov dword [rbx+8], 1 (done)
      0x5B,                                          // 56 pop rbx
      0xC3                                           // 57 ret -> back to the pool worker
   };
   const DWORD64 payloadAddress = reinterpret_cast<DWORD64>(payload);
   const DWORD64 entryAddress   = static_cast<DWORD64>(remoteEntry);
   const DWORD64 controlAddress = reinterpret_cast<DWORD64>(control);
   std::memcpy(stubBytes + 3, &payloadAddress, sizeof(payloadAddress));
   std::memcpy(stubBytes + 13, &controlAddress, sizeof(controlAddress));
   std::memcpy(stubBytes + 29, &entryAddress, sizeof(entryAddress));

   if (!protect_remote(process, stubPage, kStubPage, PAGE_READWRITE)
      || !write_remote(process, stubPage, stubBytes, sizeof(stubBytes))
      || !protect_remote(process, stubPage, kStubPage, PAGE_EXECUTE_READ)) {
      log("MANUALMAP stub-write-failed error=%lu\n", GetLastError());
      return bail();
   }

   if (mappedNow && !apply_section_protections(process, remoteBytes, ntv)) {
      log("MANUALMAP section-protection-failed\n");
      return bail();
   }
   if (mappedNow && !install_tls(process, targetPid, static_cast<std::uint64_t>(
          reinterpret_cast<std::uintptr_t>(remoteBase)), ntv, virt))
      return bail();

   // Hyperion's YARA pass walks executable allocations of 0xA000 bytes or more.  The
   // image is allocated read-write and only the code section is made executable, so
   // what matters is the executable region, not SizeOfImage.  Measured after the
   // section protections land, so a run can say whether this image sits in that window.
   {
      MEMORY_BASIC_INFORMATION info{};
      DWORD64 execBytes = 0;
      DWORD64 widest = 0;
      DWORD64 offset = 0;
      while (offset < imageSize) {
         auto *cursor = remoteBytes + offset;
         if (VirtualQueryEx(process, cursor, &info, sizeof(info)) != sizeof(info)) break;
         const DWORD exec = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE
            | PAGE_EXECUTE_WRITECOPY;
         if ((info.Protect & exec) != 0) {
            execBytes += info.RegionSize;
            if (info.RegionSize > widest) widest = info.RegionSize;
         }
         offset += info.RegionSize;
      }
      log("MANUALMAP exec-region bytes=%llu widest=%llu floor=40960 %s\x0a",
         static_cast<unsigned long long>(execBytes),
         static_cast<unsigned long long>(widest),
         widest < 40960 ? "under" : "OVER");
   }


   // -- 8. start the entry ------------------------------------------------
   // A borrowed target thread kills this target: guarded runs died within
   // milliseconds of the entry's first real API call, while the same image
   // mapped externally on a fresh remote thread left the process running.  The
   // stub therefore gets a returning variant and its own thread first; the
   // hijack path stays as the fallback for targets that refuse thread creation.
   Handle entryThread;
   bool usedRemoteThread = false;
   // Where the dispatch page's marker lives, so the watch can count how many
   // completions the pool actually ran; zero when no dispatch happened.
   std::uintptr_t dispatchMarker = 0;
   {
      // The mapper never runs the image's CRT entry, so the first capture_start
      // on a bare manual map faults before it can log anything.  The stub calls
      // AddressOfEntryPoint (DllMain / _DllMainCRTStartup) first, then the
      // capture export, and publishes both the started and done words.
      std::uint8_t entryStub[256] = {
         0x48, 0xB9, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
         0x00, 0x00, 0x48, 0xC7, 0xC2, 0x01, 0x00, 0x00,
         0x00, 0x4D, 0x31, 0xC0, 0x48, 0xBB, 0x00, 0x00,
         0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC7, 0x03,
         0x01, 0x00, 0x00, 0x00, 0xC7, 0x43, 0x0C, 0x03,
         0x00, 0x00, 0x00, 0x48, 0xB8, 0x00, 0x00, 0x00,
         0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xD0, 0x48,
         0xBB, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
         0x00, 0xC7, 0x43, 0x0C, 0x04, 0x00, 0x00, 0x00,
         0x48, 0xB9, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
         0x00, 0x00, 0x48, 0xB8, 0x00, 0x00, 0x00, 0x00,
         0x00, 0x00, 0x00, 0x00, 0xFF, 0xD0, 0x48, 0xBB,
         0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
         0x89, 0x43, 0x04, 0xC7, 0x43, 0x08, 0x01, 0x00,
         0x00, 0x00, 0xC7, 0x43, 0x0C, 0x05, 0x00, 0x00,
         0x00, 0x31, 0xC9, 0x31, 0xD2, 0x48, 0xB8, 0x00,
         0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF,
         0xE0, 0xEB, 0xFE,
      };
      const DWORD64 imageBaseAddress = reinterpret_cast<DWORD64>(remoteBase);
      const DWORD64 crtEntryAddress = static_cast<DWORD64>(
         reinterpret_cast<std::uintptr_t>(remoteBase) + nt.OptionalHeader.AddressOfEntryPoint);
      std::memcpy(entryStub + 2, &imageBaseAddress, sizeof(imageBaseAddress));
      std::memcpy(entryStub + 22, &controlAddress, sizeof(controlAddress));
      std::memcpy(entryStub + 45, &crtEntryAddress, sizeof(crtEntryAddress));
      std::memcpy(entryStub + 57, &controlAddress, sizeof(controlAddress));
      std::memcpy(entryStub + 74, &payloadAddress, sizeof(payloadAddress));
      std::memcpy(entryStub + 84, &entryAddress, sizeof(entryAddress));
      std::memcpy(entryStub + 96, &controlAddress, sizeof(controlAddress));
      // The entry runs as a thread-pool callback inside the target.  A pool
      // callback must return; the pool owns the worker.  Exiting that worker
      // through NtTerminateThread -- what this stub used to do -- kills a thread
      // the client's pool still counts on, and the client answers with 0xc0000141
      // a few seconds later.  So the stub ends in `xor eax, eax ; ret`.
      //
      // The tail is FOUND, never assumed.  It is the one `48 B8` whose eight-byte
      // immediate is still all zero -- every other `mov rax, imm64` in the blob
      // is filled in by a memcpy above -- followed by `FF E0`:
      //
      //   48 B8 00 00 00 00 00 00 00 00     mov rax, 0
      //   FF E0                            jmp rax
      //   EB FE                            jmp $
      //
      // Hard-coding this offset is what broke every run until now: the tail grew
      // a seven-byte stage store, slid from 110 to 125, and the patch at 110
      // landed inside the `done` store instead.  The worker therefore finished by
      // executing `mov rax, 0 ; jmp rax` and took the client down with a null
      // jump -- the 0xc0000005 in every single run, ours, not the client's.
      std::size_t tailAt = sizeof(entryStub);
      for (std::size_t index = 10; index + 11 < sizeof(entryStub); ++index) {
         if (entryStub[index] != 0x48 || entryStub[index + 1] != 0xB8) continue;
         if (entryStub[index + 10] != 0xFF || entryStub[index + 11] != 0xE0) continue;
         bool zeroImmediate = true;
         for (std::size_t byte = 2; byte < 10; ++byte) {
            if (entryStub[index + byte] != 0) zeroImmediate = false;
         }
         if (!zeroImmediate) continue;
         tailAt = index;
         break;
      }
      if (tailAt >= sizeof(entryStub)) {
         // Never dispatch a stub whose tail could not be located: the unpatched
         // tail is a jump to null, and that is a dead client, not a failed map.
         log("MANUALMAP tail-not-found\n");
         return bail();
      }
      const std::size_t tailRoom = sizeof(entryStub) - tailAt;
      wchar_t tailMode[16]{};
      const DWORD tailGot = GetEnvironmentVariableW(L"PRISMSHADE_ENTRY_TAIL", tailMode, 16);
      // Default is the park.  Measured 19 Nov on the bench, one variable per
      // cell, all with the blob's breadcrumb in the control page:
      //   return tail  the delivery worker resumes the pool loop and a pool
      //                worker dies ~5.9 s later executing stack garbage -
      //                every return run, patch on or off, 0xC0000005;
      //   exit tail    the worker's own teardown dies inside the client's
      //                loader walk (read at -1);
      //   park tail    the worker never resumes and the whole feed pipeline
      //                runs end to end: relay, entry flip, clear detour, and
      //                real depth records on the bridge (seq=320, format 41).
      // The park costs the pool one worker.  'r' restores the return for
      // bisecting, 'e' the exit.
      const bool returnTail = tailGot > 0 && tailMode[0] == L'r';
      const bool exitTail = tailGot > 0 && (tailMode[0] == L'e' || tailMode[0] == L'E');
      const bool waitTail = !returnTail && !exitTail;
      (void)waitTail;
      DWORD64 waitAddress = 0;
      DWORD64 exitAddress = 0;
      if (!returnTail) {
         remote_export_address(targetPid, L"kernel32.dll", "Sleep", &waitAddress);
         if (exitTail) {
            remote_export_address(targetPid, L"ntdll.dll", "RtlExitUserThread", &exitAddress);
         }
      }
      if (returnTail) {
         // One pop, not two.  The preamble (stubImage[0]) saves the worker's rbx
         // once and the blob itself pushes nothing - the "entry blob pushes it
         // again" this tail used to assume was an older blob shape.  The second
         // pop ate the return address into rbx and the ret jumped into stack
         // garbage: the 17:12 live cell (dead 758 ms) and every 19 Nov
         // return-tail cell (dead <1 s), execute at 0 in a pool worker.
         // Breadcrumb first: a dword store through rbx (the control page) right
         // before the ret, so the dump can say whether the delivery worker
         // finished its own tail or never got there.
         entryStub[tailAt] = 0xC7;      // mov dword [rbx+0x10], 0x77777777
         entryStub[tailAt + 1] = 0x43;
         entryStub[tailAt + 2] = 0x10;
         entryStub[tailAt + 3] = 0x77;
         entryStub[tailAt + 4] = 0x77;
         entryStub[tailAt + 5] = 0x77;
         entryStub[tailAt + 6] = 0x77;
         entryStub[tailAt + 7] = 0x31;      // xor eax, eax
         entryStub[tailAt + 8] = 0xC0;
         entryStub[tailAt + 9] = 0x5B;  // pop rbx
         entryStub[tailAt + 10] = 0xC3;  // ret
         for (std::size_t pad = tailAt + 11; pad < sizeof(entryStub); ++pad) entryStub[pad] = 0x90;
         log("MANUALMAP tail-return room=%llu\n",
            static_cast<unsigned long long>(tailRoom));
      } else if (exitTail && exitAddress != 0 && tailRoom >= 14) {
         entryStub[tailAt] = 0x48;      // mov rax, imm64
         entryStub[tailAt + 1] = 0xB8;
         std::memcpy(entryStub + tailAt + 2, &exitAddress, sizeof(exitAddress));
         entryStub[tailAt + 10] = 0x31; // xor ecx, ecx
         entryStub[tailAt + 11] = 0xC9;
         entryStub[tailAt + 12] = 0xFF; // jmp rax
         entryStub[tailAt + 13] = 0xE0;
         for (std::size_t pad = tailAt + 14; pad < sizeof(entryStub); ++pad) entryStub[pad] = 0x90;
         log("MANUALMAP tail-exit rtl=0x%llx\n",
            static_cast<unsigned long long>(exitAddress));
      } else if (waitAddress != 0 && tailRoom >= 17) {
         // The callback is never allowed to return: measured 0x7FFE0386, DEP, in
         // no module, i.e. the pool did not call it and there is no frame to
         // return to.  Ending the worker takes the pool down with it.  Parking it
         // in the kernel costs one idle worker and no CPU, and the hook lives on
         // the client's own render thread, so nothing here is needed afterwards.
         entryStub[tailAt] = 0xB9;      // mov ecx, -1  (INFINITE)
         entryStub[tailAt + 1] = 0xFF;
         entryStub[tailAt + 2] = 0xFF;
         entryStub[tailAt + 3] = 0xFF;
         entryStub[tailAt + 4] = 0xFF;
         entryStub[tailAt + 5] = 0x48;  // mov rax, imm64
         entryStub[tailAt + 6] = 0xB8;
         std::memcpy(entryStub + tailAt + 7, &waitAddress, sizeof(waitAddress));
         entryStub[tailAt + 15] = 0xFF; // jmp rax
         entryStub[tailAt + 16] = 0xE0;
         for (std::size_t pad = tailAt + 17; pad < sizeof(entryStub); ++pad) entryStub[pad] = 0x90;
         log("MANUALMAP tail-wait sleep=0x%llx room=%llu\n",
            static_cast<unsigned long long>(waitAddress),
            static_cast<unsigned long long>(tailRoom));
      } else {
         entryStub[tailAt] = 0x31;      // xor eax, eax
         entryStub[tailAt + 1] = 0xC0;
         entryStub[tailAt + 2] = 0x5B;  // pop rbx
         entryStub[tailAt + 3] = 0xC3;  // ret
         for (std::size_t pad = tailAt + 4; pad < sizeof(entryStub); ++pad) entryStub[pad] = 0x90;
         log("MANUALMAP tail-return fallback room=%llu\n",
            static_cast<unsigned long long>(tailRoom));
      }

      constexpr std::size_t kEntryOffset = 16;
      std::uint8_t stubImage[kEntryOffset + sizeof(entryStub)] = {};
      stubImage[0] = 0x53;  // push rbx
      stubImage[1] = 0xE9;  // jmp rel32
      const std::int32_t skip = static_cast<std::int32_t>(kEntryOffset - 6);
      std::memcpy(stubImage + 2, &skip, sizeof(skip));
      std::memcpy(stubImage + kEntryOffset, entryStub, sizeof(entryStub));
      log("MANUALMAP stub-image entry=%llu blob-at=%llu\n",
         static_cast<unsigned long long>(0), static_cast<unsigned long long>(kEntryOffset));
      // no-crt: skip the image's CRT entry and call the capture export with the
      // stub's own registers.  The first `call rax` in the blob is that CRT
      // call; NOPing it is found by pattern so no offset can drift.  Every run
      // that executed CRT init died, so the init is worth isolating from the
      // export, which does nothing at stage 6 but return.
      if (GetEnvironmentVariableW(L"PRISMSHADE_NO_CRT", nullptr, 0) > 0) {
         for (std::size_t index = 10; index + 1 < sizeof(entryStub); ++index) {
            // `mov rax, imm64` is 48 B8 plus eight bytes; the CRT call is the two
            // bytes right after it.  Requiring the mov keeps an address whose
            // bytes happen to read FF D0 from matching instead.
            if (entryStub[index] == 0xFF && entryStub[index + 1] == 0xD0
               && entryStub[index - 10] == 0x48 && entryStub[index - 9] == 0xB8) {
               entryStub[index] = 0x90;
               entryStub[index + 1] = 0x90;
               log("MANUALMAP no-crt patched offset=%llu\n",
                  static_cast<unsigned long long>(index));
               break;
            }
         }
      }
      // The stub gets its own private page rather than a slot inside the mapped
      // view: a thread started on a section-backed page did not run its first
      // instruction at all (started=0, target still alive).
      {
         // Is the address the stub calls actually mapped executable in the target?
         MEMORY_BASIC_INFORMATION info{};
         if (VirtualQueryEx(process, reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(entryAddress)),
                &info, sizeof(info))) {
                        log("MANUALMAP entry-page protect=0x%lx state=0x%lx size=0x%llx\n",
               static_cast<unsigned long>(info.Protect), static_cast<unsigned long>(info.State),
               static_cast<unsigned long long>(info.RegionSize));
         } else {
            log("MANUALMAP entry-page query-failed error=%lu\n", GetLastError());
         }
         std::uint8_t head[8]{};
         SIZE_T got = 0;
         if (ReadProcessMemory(process,
                reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(entryAddress)), head,
                sizeof(head), &got) && got == sizeof(head)) {
                        log("MANUALMAP entry-bytes %02x %02x %02x %02x %02x %02x %02x %02x\n",
               head[0], head[1], head[2], head[3], head[4], head[5], head[6], head[7]);
         } else {
            log("MANUALMAP entry-bytes unreadable error=%lu\n", GetLastError());
         }
                  log("MANUALMAP entry-addr base=0x%llx entry=0x%llx rva=0x%lx\n",
            static_cast<unsigned long long>(imageBaseAddress),
            static_cast<unsigned long long>(entryAddress),
            static_cast<unsigned long>(nt.OptionalHeader.AddressOfEntryPoint));
      }
      auto *ownStub = static_cast<std::uint8_t *>(VirtualAllocEx(process, nullptr, 0x1000,
         MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
      auto *fakePage = static_cast<std::uint8_t *>(VirtualAllocEx(process, nullptr, 0x1000,
         MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
      // The entry stub publishes into the control page, not into the dispatch page,
      // so the pool walk cannot tell a dispatched post from a queued one.  A
      // 25-byte wrapper bumps the dispatch page's marker and then jumps to the
      // stub, which is what makes the walk stop at the port that actually ran it.
      std::uintptr_t markedEntry = reinterpret_cast<std::uintptr_t>(ownStub);
      // The delivery wrapper is five instructions and no hand-rolled blob: bump
      // the dispatch page's marker so the walk can tell a run from a queue, put
      // the argument where the export expects it, and jump straight into the
      // image's own compiled DxCacheStartThread.  That export validates the
      // argument, queues the bring-up on a thread pool it creates itself, and
      // returns - a compiled return to the pool worker, not a hand-written
      // tail.  Every previous ending of the delivery worker was fatal: the
      // hand blob's return corrupted the client's pool bookkeeping (~5.9 s
      // deferred, rbx still holding the blob's control pointer), its park hung
      // the live client, and its exit died in the loader walk.  The compiled
      // export is the one road where nobody hand-writes a return.
      const auto build_entry_wrapper = [&](HANDLE target, std::uint8_t *dispatchBase,
                                           std::uint8_t *dispatchPage,
                                           std::uintptr_t *outEntry) {
         if (dispatchBase == nullptr || dispatchPage == nullptr || outEntry == nullptr) return false;
         const std::uint64_t markerAddress =
            static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(dispatchPage)) + 0x48;
         const std::uint64_t payloadAddress =
            static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(payload));
         const std::uintptr_t exportAddress = remoteEntry;
         std::uint8_t wrapper[40]{};
         std::size_t used = 0;
         wrapper[used++] = 0x48; wrapper[used++] = 0xB8;              // mov rax, marker
         std::memcpy(wrapper + used, &markerAddress, 8); used += 8;
         wrapper[used++] = 0xF0; wrapper[used++] = 0xFF; wrapper[used++] = 0x00; // lock inc [rax]
         wrapper[used++] = 0x48; wrapper[used++] = 0xB9;              // mov rcx, payload
         std::memcpy(wrapper + used, &payloadAddress, 8); used += 8;
         wrapper[used++] = 0x48; wrapper[used++] = 0xB8;              // mov rax, export
         std::memcpy(wrapper + used, &exportAddress, 8); used += 8;
         wrapper[used++] = 0xFF; wrapper[used++] = 0xE0;              // jmp rax
         const std::uintptr_t wrapperAddress =
            reinterpret_cast<std::uintptr_t>(dispatchBase) + 0x800;
         if (!write_remote(target, reinterpret_cast<void *>(wrapperAddress), wrapper, used))
            return false;
         // The page is written once and then read-execute; a stub page that stays
         // RWX is a plain scan answer.
         protect_remote(target, dispatchBase, 0x1000, PAGE_EXECUTE_READ);
         *outEntry = wrapperAddress;
         return true;
      };
      if (ownStub == nullptr || fakePage == nullptr) {
         log("MANUALMAP tpio-alloc-failed error=%lu\n", GetLastError());
      } else if (!write_remote(process, ownStub, stubImage, sizeof(stubImage))) {
         log("MANUALMAP stub-write-failed error=%lu\n", GetLastError());
      } else if (!build_entry_wrapper(process, ownStub, fakePage, &markedEntry)) {
         log("MANUALMAP wrapper-write-failed error=%lu\n", GetLastError());
      } else if (GetEnvironmentVariableW(L"PRISMSHADE_NO_ENTRY", nullptr, 0) > 0) {
         log("MANUALMAP entry-skipped map-only=1\n");
      } else if (dispatch_via_thread_pool(process, targetPid,
                    reinterpret_cast<void *>(markedEntry),
                    reinterpret_cast<std::uint64_t>(fakePage),
                    // ApcContext zero, reference-exact (xspyinj posts 0).  The
                    // wrapper and the blob both ignore the callback arguments,
                    // so the payload pointer here bought nothing - and a
                    // non-null context on a TP_DIRECT post is the one deviation
                    // from the measured-good shape left standing.
                    0)) {
         usedRemoteThread = true;
         dispatchMarker = reinterpret_cast<std::uintptr_t>(fakePage) + 0x48;
         log("MANUALMAP tpio-dispatched stub=0x%llx\n",
            static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(ownStub)));
      } else {
         log("MANUALMAP tpio-failed stage=%s\n", dispatch_stage());
         // Measured on the live client: CreateRemoteThread against Roblox
         // returns a handle and GetThreadId succeeds, but the thread never
         // runs a single instruction of the stub (stub-never-ran after=5000ms,
         // started=0), so the pool dispatch above stays the working route.  A
         // private thread is only a fallback for targets that allow it.
         entryThread.reset(CreateRemoteThread(process, nullptr, 0,
            reinterpret_cast<LPTHREAD_START_ROUTINE>(ownStub), payload, 0, nullptr));
         if (entryThread) {
            usedRemoteThread = true;
            log("MANUALMAP entry-thread tid=%lu stub=0x%llx\n",
               GetThreadId(entryThread.get()),
               static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(ownStub)));
         } else {
            log("MANUALMAP entry-thread-refused error=%lu\n", GetLastError());
         }
      }
      // The thread-pool path reports its own failure above; only a refused
      // CreateRemoteThread has an error worth printing here.
   }

   // Bisect: the image is in the target and nothing has been called in it.  If a
   // client survives this, the map is safe and only the entry is fatal; if it
   // dies here, the mapped image itself is what the client reacts to.
   if (GetEnvironmentVariableW(L"PRISMSHADE_NO_ENTRY", nullptr, 0) > 0) {
      log("MANUALMAP map-only return=1\n");
      return true;
   }

   HijackedThread hijack;
   if (!usedRemoteThread) {
   if (!pick_thread(targetPid, hijack)) {
      log("MANUALMAP no-thread-available target=%lu\n", targetPid);
      return bail();
   }

   CONTEXT context = hijack.saved;
   // RSP 16-byte aligned on entry to the stub, so the entry sees the x64
   // invariant RSP % 16 == 8 after the stub's `call rax`.  The stub loads RCX
   // itself, immune to the syscall-return RCX clobber.
   // The stub starts with `push rbx` then `call rax`: RSP must be 8 (mod 16) at
   // stub entry so the callee sees the ABI's 8 (mod 16) after the call.
   context.Rsp = (hijack.saved.Rsp & ~DWORD64(0xF)) - 8;
   context.Rip = reinterpret_cast<DWORD64>(stubPage);
   context.Rcx = payloadAddress;
   context.ContextFlags = CONTEXT_FULL;

   if (!nt::succeeded(nt::NtSetContextThread(hijack.thread.get(), &context))) {
      log("MANUALMAP set-context-failed error=%lu\n", GetLastError());
      nt::NtResumeThread(hijack.thread.get(), nullptr);
      return bail();
   }
   log("MANUALMAP thread-hijacked rid=%lu tid=%lu stub=0x%llx stack=0x%llx\n",
      targetPid, GetThreadId(hijack.thread.get()),
      static_cast<unsigned long long>(context.Rip),
      static_cast<unsigned long long>(context.Rsp));
   nt::NtResumeThread(hijack.thread.get(), nullptr);
   hijack.suspended = false;
   }

   // ── 9. wait for entry completion ─────────────────────────────────────────
   // The compiled export returns as soon as the bring-up is queued on the
   // thread pool it created: the control page's started/done words belong to
   // the retired hand blob and never move now.  Completion here is the private
   // pool having taken the work (bridge +0x908: 1 queued, 2 worker entered) -
   // the stage word then carries the route's own progress under the watch.
   DWORD entryResult = ERROR_UNHANDLED_EXCEPTION;
   bool started = false;
   bool released = false;
   bool finished = false;
   bool controlLost = false;
   unsigned lastStage = 0;
   DWORD maxRuntimeStage = 0;
   const ULONGLONG waitBegan = GetTickCount64();
   ULONGLONG startedAt = waitBegan;

   for (;;) {
      RemoteControl state{};
      if (!read_remote(process, control, &state, sizeof(state))) {
         log("MANUALMAP control-unreadable\n");
         controlLost = true;
         break;
      }
      lastStage = static_cast<unsigned>(state.stage);
      if (payload != nullptr) {

         DWORD liveStage = 0;
         if (ReadProcessMemory(process,
                reinterpret_cast<const std::uint8_t *>(payload)
                   + offsetof(ManualMapArg, stage),
                &liveStage, sizeof(liveStage), nullptr)
            && liveStage > maxRuntimeStage)
            maxRuntimeStage = liveStage;
      }
      // Queued or running counts as started: the compiled export does not
      // publish the control words its blob predecessor did.
      std::uint64_t poolState = 0;
      if (argument.bridgeBase != 0
          && argument.bridgeSize > 0x908 + sizeof(std::uint64_t)) {
         read_remote(process, reinterpret_cast<const void *>(
            static_cast<std::uintptr_t>(argument.bridgeBase) + 0x908),
            &poolState, sizeof(poolState));
      }
      if ((state.started != 0 || poolState >= 1 || lastStage != 0) && !started) {
         started = true;
         startedAt = GetTickCount64();
         log("MANUALMAP stub-started pool=%llu stage=%lu\n",
            static_cast<unsigned long long>(poolState), lastStage);
      }
      if (state.done || poolState >= 2) {
         finished = true;
         entryResult = state.done ? state.result : ERROR_SUCCESS;
         break;
      }
      // A target that exits mid-entry is the one case worth dropping the wait
      // for; the full timeout would only delay teardown on a dead process.
      if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0) {
         log("MANUALMAP target-exited-during-entry\n");
         break;
      }
      const ULONGLONG now = GetTickCount64();
      // Timed release: five seconds after the entry starts, the valve opens.
      // Opt-in (PRISMSHADE_RELEASE_WORKER): with the park tail the release is
      // the measured death - waking the worker sends it into the pool loop the
      // return cells died in.  Kept for bisecting the hold on a live client.
      wchar_t releaseWanted[8]{};
      if (releaseEvent != nullptr && started && !released
          && now - startedAt >= 5000
          && GetEnvironmentVariableW(L"PRISMSHADE_RELEASE_WORKER",
             releaseWanted, 8) > 0) {
         released = true;
         SetEvent(releaseEvent);
         log("MANUALMAP release signaled after=%llums\n",
            static_cast<unsigned long long>(now - startedAt));
      }
      if (!started && now - waitBegan >= kStubStartMilliseconds) {
         log("MANUALMAP stub-never-ran after=%llums\n",
            static_cast<unsigned long long>(now - waitBegan));
         break;
      }
      if (started && now - startedAt >= kWaitMilliseconds) {
         log("MANUALMAP entry-timeout after=%llums\n",
            static_cast<unsigned long long>(now - startedAt));
         break;
      }
      Sleep(5);
   }

   if (hijack.thread) {
   // ── 10. restore the thread, whatever happened ────────────────────────────
   // The thread is parked in the stub, so putting the saved context back is
   // always safe — and on the failure path it is the difference between a
   // failed injection and a target stuck on a thread that never returns.
   nt::NtSuspendThread(hijack.thread.get(), nullptr);
   if (!finished) {
      alignas(16) CONTEXT parked{};
      parked.ContextFlags = CONTEXT_FULL;
      if (nt::succeeded(nt::NtGetContextThread(hijack.thread.get(), &parked))) {
         log("MANUALMAP parked-rip=0x%llx rsp=0x%llx\n",
            static_cast<unsigned long long>(parked.Rip),
            static_cast<unsigned long long>(parked.Rsp));
      }
   }
   hijack.saved.ContextFlags = CONTEXT_FULL;
   nt::NtSetContextThread(hijack.thread.get(), &hijack.saved);
   nt::NtResumeThread(hijack.thread.get(), nullptr);
   }

   if (!finished) {
      log("MANUALMAP entry-incomplete started=%u stage=%u control=%s\n", started ? 1U : 0U,
         lastStage,
         controlLost ? "lost" : "readable");
      DWORD runtimeStage = 0;
      if (payload != nullptr) {
         ReadProcessMemory(process,
            reinterpret_cast<const std::uint8_t *>(payload) + offsetof(ManualMapArg, stage),
            &runtimeStage, sizeof(runtimeStage), nullptr);
      }
      log("MANUALMAP entry-runtime-stage last=%lu peak=%lu\n",
         static_cast<unsigned long>(runtimeStage),
         static_cast<unsigned long>(maxRuntimeStage));
      // An entry that never returned may still reference the stub, the argument
      // and this thread's stack; unmapping now turns a stall into an access
      // violation.  Leave the mapping resident for the next teardown.
      return false;
   }    // A private mapping with intact DOS/PE headers is a module a scanner can
    // walk, name and signature -- and the client terminates itself with
    // 0xc0000141 once it finds one, whatever base the image landed at.  The
    // entry has returned by now and nothing re-reads the headers, so blank the
    // header page: the image reads as anonymous committed memory.  Sections
    // begin on the next page boundary, so no live code or data is touched.
    // keep-headers.txt beside the host turns this off: the blanking is the only
    // thing the mapper writes into the target after a clean entry, so a run
    // without it separates a fatal blank from a fatal entry.
    const bool blankHeaders =
       GetEnvironmentVariableW(L"PRISMSHADE_KEEP_HEADERS", nullptr, 0) == 0;
    log("MANUALMAP headers blank=%u base=%p\n", blankHeaders ? 1UL : 0UL,
       reinterpret_cast<void *>(static_cast<std::uintptr_t>(argument.imageBase)));
    if (argument.imageBase != 0 && blankHeaders) {
       void *headerPage = reinterpret_cast<void *>(static_cast<std::uintptr_t>(argument.imageBase));
       std::vector<std::uint8_t> blank(0x1000, 0);
       // An image-mapped view refuses PAGE_READWRITE with 0xc000010a
       // (STATUS_INVALID_PAGE_PROTECTION) - the shell keeps the section's own
       // access.  PAGE_EXECUTE_READWRITE is accepted on the same page, which is
       // what the erase needs; the page still ends up readable to a scanner.
       bool protectedPage =
          protect_remote(process, headerPage, 0x1000, PAGE_READWRITE);
       if (!protectedPage)
          protectedPage = protect_remote(process, headerPage, 0x1000,
             PAGE_EXECUTE_READWRITE);
       if (protectedPage)
          write_remote(process, headerPage, blank.data(), blank.size());
       // Logged after the write: the mapper does nothing else to the target
       // before it returns, so whether this line appears is what tells a fall
       // from a death caused by the blank itself.
       log("MANUALMAP headers blanked base=%p ok=%u\n", headerPage,
          protectedPage ? 1UL : 0UL);
    }

    // The client can die seconds after a clean entry return, and a log that ends
   // at "complete" cannot say when or at which stage.  Sample both for three
   // seconds so the next run pins the moment of death.
   if (payload != nullptr) {
      DWORD watched = 0xFFFFFFFF;
      std::uint64_t relayDone = 0;
   std::uint64_t relay2Done = 0;
   std::uint64_t clearDone = 0;
      // A spin, not a sleep.  The stage word is the only evidence that survives
      // a dead client, and the detours overwrite it several times inside one
      // frame: at 10 ms the log shows whichever value the loop happened to land
      // on, which is how a run that walked four stages reads as if it reached
      // one.  Sleep(0) yields the rest of the timeslice, so the poll runs in the
      // kilohertz and every write of the 32-bit word is caught with a
      // microsecond stamp.
      // Taken before the first frame under the detour: whatever the client frees
      // between here and the fault exists only in this list.
      const std::vector<ExecRegion> execSnapshot = snapshot_exec_regions(process);
      log("MANUALMAP regions snapshot=%zu\n", execSnapshot.size());
      LARGE_INTEGER watchFrequency{};
      QueryPerformanceFrequency(&watchFrequency);
      LARGE_INTEGER watchStart{};
      QueryPerformanceCounter(&watchStart);
      long long relayMicros = -1;
      // The private-pool proof is logged live, on change: a post-mortem read
      // fails with the process, which is how the marker would never reach the
      // log of the one run that dies.
      std::uint64_t poolWatched = 0;
      // The blob's control words and tail breadcrumb, polled live: the dump is
      // a mini and does not carry the control page, so the log is the only
      // record of how far the delivery worker got.
      std::uint32_t controlWatched[5] = {0, 0, 0, 0, 0};
      std::uint32_t markerWatched = 0;
      const long long budgetMicros = 30000000LL;   // the 3000 x 10 ms window
      for (;;) {
         LARGE_INTEGER now{};
         QueryPerformanceCounter(&now);
         const unsigned long long elapsed =
            static_cast<unsigned long long>((now.QuadPart - watchStart.QuadPart)
               * 1000000LL / watchFrequency.QuadPart);
         DWORD runtimeNow = 0;
         if (ReadProcessMemory(process,
                reinterpret_cast<const std::uint8_t *>(payload) + offsetof(ManualMapArg, stage),
                &runtimeNow, sizeof(runtimeNow), nullptr) && runtimeNow != watched) {
            log("MANUALMAP watch t=%lluus stage=%lu\n", elapsed,
               static_cast<unsigned long>(runtimeNow));
            watched = runtimeNow;
         }
         if (argument.bridgeBase != 0) {
            std::uint64_t poolNow = 0;
            if (read_remote(process, reinterpret_cast<const void *>(
                   static_cast<std::uintptr_t>(argument.bridgeBase) + 0x908),
                   &poolNow, sizeof(poolNow)) && poolNow != poolWatched) {
               log("MANUALMAP pool t=%lluus marker=%llu (%s)\n", elapsed,
                  static_cast<unsigned long long>(poolNow),
                  poolNow == 0 ? "fallback" : poolNow == 1 ? "queued" : "ran");
               poolWatched = poolNow;
            }
         }
         // The dispatch-page marker: a second posted completion that eventually
         // ran the blob a second time shows up here as a second bump.  The
         // wrapper bumps it before the blob's first instruction, so a count
         // above one with one `ran` is a queued completion executing late.
         if (dispatchMarker != 0) {
            std::uint32_t markerNow = 0;
            if (read_remote(process, reinterpret_cast<const void *>(dispatchMarker),
                   &markerNow, sizeof(markerNow)) && markerNow != markerWatched) {
               log("MANUALMAP dispatch t=%lluus marker=%lu\n", elapsed,
                  static_cast<unsigned long>(markerNow));
               markerWatched = markerNow;
            }
         }
         if (payload != nullptr && control != nullptr) {
            std::uint32_t controlNow[5] = {};
            if (read_remote(process, control, controlNow,
                   static_cast<SIZE_T>(sizeof(controlNow))) && std::memcmp(controlNow, controlWatched,
                   sizeof(controlNow)) != 0) {
               log("MANUALMAP control t=%lluus started=%lu result=%lu done=%lu "
                  "stage=%lu tail=0x%lx\n", elapsed,
                  static_cast<unsigned long>(controlNow[0]),
                  static_cast<unsigned long>(controlNow[1]),
                  static_cast<unsigned long>(controlNow[2]),
                  static_cast<unsigned long>(controlNow[3]),
                  static_cast<unsigned long>(controlNow[4]));
               std::memcpy(controlWatched, controlNow, sizeof(controlNow));
            }
         }
         if (WaitForSingleObject(process, 0) != WAIT_TIMEOUT) {
            log("MANUALMAP watch client-gone t=%lluus stage=%lu\n", elapsed,
               static_cast<unsigned long>(watched));
            break;
         }
         if (elapsed >= static_cast<unsigned long long>(budgetMicros)) {
            // The window is closing with the client still up: this is the only
            // moment a hung client can be sampled instead of killed blind.
            log_thread_rips(process, L"at-budget");
            break;
         }
         // The page the fatal rip lands in is read from the fault record, never
         // from a literal: whatever address the next client faults on is the one
         // whose state gets tracked from the moment the record names it.
         {
            static std::uint64_t lastRipPage = 0;
            static DWORD lastState = 0xFFFFFFFF;
            static DWORD lastProtect = 0xFFFFFFFF;
            static DWORD lastType = 0xFFFFFFFF;
            static std::uint64_t lastAlloc = 0;
            std::uint64_t faultRecord[6]{};
            std::uint64_t rip = 0;
            if (argument.bridgeBase != 0
                && read_remote(process,
                      reinterpret_cast<const void *>(static_cast<std::uintptr_t>(
                         argument.bridgeBase) + 0x760),
                      faultRecord, sizeof(faultRecord))
                && faultRecord[5] != 0)
               rip = faultRecord[1];
            const std::uint64_t ripPage = rip & ~static_cast<std::uint64_t>(0xFFF);
            if (ripPage != 0) {
               MEMORY_BASIC_INFORMATION page{};
               if (VirtualQueryEx(process,
                      reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(ripPage)),
                      &page, sizeof(page)) == sizeof(page)) {
                  const DWORD state = page.State;
                  const std::uint64_t alloc = static_cast<std::uint64_t>(
                     reinterpret_cast<std::uintptr_t>(page.AllocationBase));
                  if (ripPage != lastRipPage || state != lastState
                      || page.Protect != lastProtect || page.Type != lastType
                      || alloc != lastAlloc) {
                     log("MANUALMAP arena-page t=%lluus rip=0x%llx page=0x%llx state=0x%lx protect=0x%lx type=0x%lx base=0x%llx size=0x%llx\n",
                        elapsed, static_cast<unsigned long long>(rip),
                        static_cast<unsigned long long>(ripPage),
                        static_cast<unsigned long>(state),
                        static_cast<unsigned long>(page.Protect),
                        static_cast<unsigned long>(page.Type),
                        static_cast<unsigned long long>(alloc),
                        static_cast<unsigned long long>(page.RegionSize));
                     lastRipPage = ripPage;
                     lastState = state;
                     lastProtect = page.Protect;
                     lastType = page.Type;
                     lastAlloc = alloc;
                  }
               }
            }
         }
         // The stub's vectored handler records the fault this client cannot be
         // debugged for: code, rip, information[0..1], thread id, count.  The
         // process outlives the first one by a few hundred milliseconds, so the
         // rip is resolved against the module list while it can still be read.
         {
            std::uint64_t record[6]{};
            static std::uint64_t faultsSeen = 0;
            if (argument.bridgeBase != 0
                && read_remote(process,
                      reinterpret_cast<const void *>(static_cast<std::uintptr_t>(
                         argument.bridgeBase) + 0x760),
                      record, sizeof(record))
                && record[5] != 0 && record[5] != faultsSeen && faultsSeen < 4) {
               // Four faults is the whole story; a storm past that is a count, not
               // a megabyte of vtable rows.  The 16:57 cell dumped 1335 of them and
               // burned a core spinning while the client was already dying.
               faultsSeen = record[5];
               ModuleRange ranges[512]{};
               const std::size_t moduleCount =
                  module_ranges(GetProcessId(process), ranges, 512);
               DWORD64 owned = 0;
               const wchar_t *owner =
                  module_of_any(process, ranges, moduleCount, record[1], &owned);
               log("MANUALMAP fault n=%llu code=0x%llx rip=0x%llx module=%ls+0x%llx info0=0x%llx info1=0x%llx tid=%llu\n",
                  static_cast<unsigned long long>(record[5]),
                  static_cast<unsigned long long>(record[0]),
                  static_cast<unsigned long long>(record[1]), owner,
                  static_cast<unsigned long long>(owned),
                  static_cast<unsigned long long>(record[2]),
                  static_cast<unsigned long long>(record[3]),
                  static_cast<unsigned long long>(record[4]));
               // What the rip actually points at: an image page that lost execute,
               // a private page that never had it, or a freed reservation.  The
               // allocation base is what separates our own trampoline page from
               // the client's memory, so it is read here and not inferred.
               MEMORY_BASIC_INFORMATION faultPage{};
               if (VirtualQueryEx(process,
                      reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(record[1])),
                      &faultPage, sizeof(faultPage)) == sizeof(faultPage)) {
                  unsigned char head[16]{};
                  read_remote(process,
                     reinterpret_cast<const void *>(static_cast<std::uintptr_t>(record[1])),
                     head, sizeof(head));
                  char hex[3 * 16 + 1]{};
                  for (std::size_t i = 0; i < sizeof(head); ++i)
                     std::snprintf(hex + i * 3, 4, "%02x ", head[i]);
                  log("MANUALMAP fault-page base=%p alloc=%p size=0x%llx state=0x%lx protect=0x%lx type=0x%lx bytes=%s\n",
                     faultPage.BaseAddress, faultPage.AllocationBase,
                     static_cast<unsigned long long>(faultPage.RegionSize),
                     static_cast<unsigned long>(faultPage.State),
                     static_cast<unsigned long>(faultPage.Protect),
                     static_cast<unsigned long>(faultPage.Type), hex);
               }
               // Which executable region the rip used to live in.  A region that
               // was committed and executable at map time and is gone now is the
               // arena that held the code the pointer still names.
               {
                  const std::vector<ExecRegion> after = snapshot_exec_regions(process);
                  std::size_t dropped = 0;
                  for (const ExecRegion &before : execSnapshot) {
                     bool still = false;
                     for (const ExecRegion &alive : after) {
                        if (alive.base == before.base && alive.size == before.size) {
                           still = true;
                           break;
                        }
                     }
                     if (still) continue;
                     ++dropped;
                     log("MANUALMAP region-drop base=0x%llx size=0x%llx protect=0x%lx type=0x%lx rip-inside=%d\n",
                        static_cast<unsigned long long>(before.base),
                        static_cast<unsigned long long>(before.size),
                        static_cast<unsigned long>(before.protect),
                        static_cast<unsigned long>(before.type),
                        (record[1] >= before.base
                           && record[1] < before.base + before.size) ? 1 : 0);
                  }
                  log("MANUALMAP region-diff before=%zu after=%zu dropped=%zu\n",
                     execSnapshot.size(), after.size(), dropped);
               }
               // The faulting thread's stack, named the same way: the caller of
               // a wild indirect jump is usually still on it, one frame up.
               HANDLE faultThread = OpenThread(THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                  FALSE, static_cast<DWORD>(record[4]));
               if (faultThread != nullptr) {
                  CONTEXT context{};
                  context.ContextFlags = CONTEXT_CONTROL;
                  if (GetThreadContext(faultThread, &context) != FALSE) {
                     std::uint64_t frames[16]{};
                     if (read_remote(process,
                            reinterpret_cast<const void *>(
                               static_cast<std::uintptr_t>(context.Rsp)),
                            frames, sizeof(frames))) {
                        for (std::size_t f = 0; f < 16 && frames[f] != 0; ++f) {
                           DWORD64 frameOffset = 0;
                           const wchar_t *frameOwner = module_of_any(process, ranges,
                              moduleCount, frames[f], &frameOffset);
                           log("MANUALMAP fault-stack %zu=0x%llx %ls+0x%llx\n", f,
                              static_cast<unsigned long long>(frames[f]), frameOwner,
                              static_cast<unsigned long long>(frameOffset));
                        }
                        // Which table handed the thread an address it could not
                        // execute: the slot whose value equals the rip.  Scanning
                        // the faulting thread's own words finds it without
                        // guessing which object the frame was holding.
                        for (std::size_t f = 0; f < 16 && frames[f] != 0; ++f) {
                           std::uint64_t entries[128]{};
                           if (!read_remote(process,
                                  reinterpret_cast<const void *>(
                                     static_cast<std::uintptr_t>(frames[f])),
                                  entries, sizeof(entries)))
                              continue;
                           for (std::size_t slot = 0; slot < 128; ++slot) {
                              if (entries[slot] != record[1]) continue;
                              DWORD64 tableOffset = 0;
                              const wchar_t *tableOwner = module_of_any(process, ranges,
                                 moduleCount, frames[f], &tableOffset);
                              log("MANUALMAP fault-vtable table=0x%llx %ls+0x%llx slot=0x%zx value=0x%llx\n",
                                 static_cast<unsigned long long>(frames[f]), tableOwner,
                                 static_cast<unsigned long long>(tableOffset), slot,
                                 static_cast<unsigned long long>(entries[slot]));
                              for (std::size_t k = 0; k < 128; k += 8) {
                                 char row[512]{};
                                 int used = std::snprintf(row, sizeof(row),
                                    "MANUALMAP fault-vtable[0x%zx]", k);
                                 for (std::size_t j = 0; j < 8 && used > 0
                                        && static_cast<std::size_t>(used) < sizeof(row); ++j) {
                                    DWORD64 entryOffset = 0;
                                    const wchar_t *entryOwner = module_of_any(process, ranges,
                                       moduleCount, entries[k + j], &entryOffset);
                                    used += std::snprintf(row + used,
                                       sizeof(row) - static_cast<std::size_t>(used),
                                       " 0x%zx:%ls+0x%llx", k + j, entryOwner,
                                       static_cast<unsigned long long>(entryOffset));
                                 }
                                 log("%s\n", row);
                              }
                           }
                        }
                        // No stack word held it as a table, so search the two
                        // modules the failing frame lives in for the value
                        // itself: if the target was read out of a table, that
                        // table contains it, and the offset names the slot.
                        // That question is answered - no slot held it - so the
                        // sweep is off unless a run asks for it by name.
                        const bool slotScan =
                           GetEnvironmentVariableW(L"PRISMSHADE_FAULT_SLOT_SCAN",
                              nullptr, 0) != 0;
                        if (!slotScan)
                           log("MANUALMAP fault-slot-scan disabled\n");
                        for (std::size_t m = 0; slotScan && m < moduleCount; ++m) {
                           if (!name_starts_with(ranges[m].name, L"d3d11")
                               && !name_starts_with(ranges[m].name, L"dxgi"))
                              continue;
                           // Page at a time: an image with one uncommitted hole
                           // would otherwise fail a whole-image read and pass off
                           // as "not present" without saying so.
                           std::size_t pagesRead = 0;
                           std::size_t hits = 0;
                           for (std::size_t page = 0; page < ranges[m].size; page += 0x1000) {
                              std::uint8_t pageBytes[0x1000]{};
                              if (!read_remote(process,
                                     reinterpret_cast<const void *>(
                                        static_cast<std::uintptr_t>(ranges[m].base + page)),
                                     pageBytes, sizeof(pageBytes)))
                                 continue;
                              ++pagesRead;
                              for (std::size_t at = 0; at + 8 <= sizeof(pageBytes); at += 8) {
                                 std::uint64_t value = 0;
                                 std::memcpy(&value, pageBytes + at, sizeof(value));
                                 if (value != record[1]) continue;
                                 ++hits;
                                 log("MANUALMAP fault-slot %ls+0x%zx holds=0x%llx\n",
                                    ranges[m].name, page + at,
                                    static_cast<unsigned long long>(value));
                              }
                           }
                           log("MANUALMAP fault-slot-scan %ls pages=%zu/%zu hits=%zu\n",
                              ranges[m].name, pagesRead,
                              static_cast<std::size_t>(ranges[m].size / 0x1000), hits);
                        }
                     }
                  }
                  CloseHandle(faultThread);
               }
            }
         }
         // The OM route publishes its trampoline image rather than copying it;
         // completing that handoff is this host's job, on the same thread that
         // is already sampling the stage word.  Each pass opens three page
         // protections, so it runs on a 2 ms clock of its own instead of once
         // per spin.
         if (argument.bridgeBase != 0
             && (relayMicros < 0 || elapsed - static_cast<unsigned long long>(relayMicros) >= 2000)) {
            relayMicros = static_cast<long long>(elapsed);
            complete_om_relay(process, argument.bridgeBase, argument.trampolineBase,
               &relayDone);
            // The mid-frame entry is published from inside the client only after
            // the context exists, so it arrives after the Present record.
            complete_om_relay(process, argument.bridgeBase, argument.trampolineBase,
               &relay2Done, BridgeRelay2Offset, BridgeRelay2StepsOffset,
               BridgeRelay2AckOffset);
            complete_om_relay(process, argument.bridgeBase, argument.trampolineBase,
               &clearDone, BridgeClearOffset, BridgeClearStepsOffset,
               BridgeClearAckOffset);
         }
         // One millisecond, not a yield: the stage word is overwritten several
         // times a frame and this still catches every write, without turning the
         // watch into a kilohertz spin that saturates a core for thirty seconds.
         Sleep(1);
      }
      // Whatever the storm did beyond the four that were dumped, the count is the
      // finding and it goes in one line.
      if (argument.bridgeBase != 0) {
         std::uint64_t record[6]{};
         if (read_remote(process,
                reinterpret_cast<const void *>(static_cast<std::uintptr_t>(
                   argument.bridgeBase) + 0x760),
                record, sizeof(record)))
            log("MANUALMAP fault-total n=%llu\n", static_cast<unsigned long long>(record[5]));
      }
   }

   DWORD finalStage = 0;
   if (payload != nullptr) {
      ReadProcessMemory(process,
         reinterpret_cast<const std::uint8_t *>(payload) + offsetof(ManualMapArg, stage),
         &finalStage, sizeof(finalStage), nullptr);
   }
   log("MANUALMAP entry-result result=%lu stage=%lu peak=%lu\n",
      static_cast<unsigned long>(entryResult), static_cast<unsigned long>(finalStage),
      static_cast<unsigned long>(maxRuntimeStage));
   // Private-pool proof: 0 = the pool never queued (borrowed worker ran the
   // entry), 1 = queued on the private pool, 2 = the pool's worker entered
   // init.  Lives outside the stage word, which run_init rewrites in
   // microseconds (delivery-shapes 19 Nov, marker caveat).
   if (argument.bridgeBase != 0) {
      std::uint64_t poolMarker = 0;
      if (read_remote(process, reinterpret_cast<const void *>(
             static_cast<std::uintptr_t>(argument.bridgeBase) + 0x908),
             &poolMarker, sizeof(poolMarker)))
         log("MANUALMAP pool marker=%llu (0=fallback 1=queued 2=ran)\n",
            static_cast<unsigned long long>(poolMarker));
   }
   // Identity and timing print before any counter read: both live in the bridge
   // and survive the client, while the counter page read fails on a dead handle -
   // which is exactly how `om33=0` was read off a corpse for six runs.
   if (argument.bridgeBase != 0) {
      {
         std::uint64_t who[5]{};
         if (read_remote(process, reinterpret_cast<const void *>(
                static_cast<std::uintptr_t>(argument.bridgeBase) + 0x700),
                who, sizeof(who))) {
            BridgeRelayImage omRecord{};
            const bool omRead = read_remote(process,
               reinterpret_cast<const void *>(static_cast<std::uintptr_t>(
                  argument.bridgeBase) + BridgeRelayOffset),
               &omRecord, sizeof(omRecord));
            std::uint64_t firstOm = 0;
            read_remote(process, reinterpret_cast<const void *>(
               static_cast<std::uintptr_t>(argument.bridgeBase) + 0x730),
               &firstOm, sizeof(firstOm));
            LARGE_INTEGER freq{};
            QueryPerformanceFrequency(&freq);
            const long long deltaMs = (firstOm != 0 && gLastFlipQpc != 0 && freq.QuadPart != 0)
               ? static_cast<long long>((static_cast<long long>(firstOm) - gLastFlipQpc)
                     * 1000 / freq.QuadPart)
               : -1;
            log("MANUALMAP first-om qpc=%llu flip-qpc=%lld delta-ms=%lld %s\n",
               static_cast<unsigned long long>(firstOm),
               static_cast<long long>(gLastFlipQpc), deltaMs,
               firstOm == 0 ? "never-called"
                            : (deltaMs >= 0 ? "after-flip" : "before-flip"));
            log("MANUALMAP entry-identity context=0x%llx table=0x%llx slot33=0x%llx "
                "slot8=0x%llx hook=0x%llx flipped=0x%llx match=%u\n",
               static_cast<unsigned long long>(who[0]),
               static_cast<unsigned long long>(who[1]),
               static_cast<unsigned long long>(who[2]),
               static_cast<unsigned long long>(who[3]),
               static_cast<unsigned long long>(who[4]),
               static_cast<unsigned long long>(omRead ? omRecord.entry : 0),
               omRead && who[2] == omRecord.entry ? 1U : 0U);
         } else {
            log("MANUALMAP entry-identity unreadable\n");
         }
      }
   }
   // The detours keep their own counts: a patch that is installed but never called
   // and a detour that is called without a depth view need different fixes.
   if (argument.bridgeBase != 0) {
      // The stub publishes eight slots: three detour entries, views held, samples
      // tried, samples accepted, shader entries and no-held-view shader sets.
      // Reading six dropped exactly the two that separate "the shader hook never
      // ran" from "it ran without a view to sample".
      std::uint64_t counters[8]{};
      if (read_remote(process, reinterpret_cast<const void *>(
             static_cast<std::uintptr_t>(argument.bridgeBase) + 0x5A0),
             counters, sizeof(counters))) {
         // (identity and timing were read above, before this guard)
         log("MANUALMAP detour-counts om33=%llu om34=%llu clear=%llu held=%llu samples=%llu ok=%llu shader=%llu no-held=%llu\n",
            static_cast<unsigned long long>(counters[0]),
            static_cast<unsigned long long>(counters[1]),
            static_cast<unsigned long long>(counters[2]),
            static_cast<unsigned long long>(counters[3]),
            static_cast<unsigned long long>(counters[4]),
            static_cast<unsigned long long>(counters[5]),
            static_cast<unsigned long long>(counters[6]),
            static_cast<unsigned long long>(counters[7]));
      }
   }
   // The stub parks its last memory-API refusal in the arg page's reserved word.
   // A failing protect inside a guarded client is worth one line.
   if (payload != nullptr) {
      DWORD64 stubLastError = 0;
      if (ReadProcessMemory(process,
             reinterpret_cast<const std::uint8_t *>(payload) + offsetof(ManualMapArg, eventHandle),
             &stubLastError, sizeof(stubLastError), nullptr)
          && stubLastError != 0) {
         log("MANUALMAP stub-memory-error=%llu stage=%lu\n",
            static_cast<unsigned long long>(stubLastError),
            static_cast<unsigned long>(finalStage));
      }
   }

   // Table swap, host side.  The runtime published its Present entry; the copy of
   // the object's method table, the patched slot and the object's pointer are all
   // written from here, so no memory API runs inside the client and no code page
   // is touched anywhere.  This is the shape the reference external uses.
   // bodyStage 18 is the runtime's own external-swap mode.  It travels in the
   // argument page rather than an environment variable: the client was launched
   // long before this process existed, so it never inherits our environment and
   // an env-selected mode silently fell through to the inline path.
   // Bisect: the stub still maps, arms and acquires the context; the table clone
   // and its cave thunk are not written at all.  The probe-only run published a
   // viewport and then died, so this removes the last two writes this host makes
   // into the client and leaves only the stub's own bring-up.
   const bool cloneSkipped = flag_file_present(L"prismshade-no-clone.flag");
   if (cloneSkipped)
      log("MANUALMAP clone-skipped object=0x%llx no-writes\n",
         static_cast<unsigned long long>(argument.swapchainObject));
   // With the clone skipped the capture can still be installed: the stub now
   // publishes its request from run_init on our own thread, so nothing here needs
   // a Present hook to exist first.  That is the depth route with no swapchain
   // write anywhere - the experiment this bisect was built to reach.
   // The inline-entry route patches OMSetRenderTargets' own prologue inside
   // d3d11's .text - three altered function entries in image code.  A client that
   // hashes its loaded sections sees that and ends the process seconds later,
   // which is the late death the logs show: a clean three seconds, then gone.
   // The reference external never writes a prologue.  It clones the method table
   // into a private page, points one slot at a thunk that lives in a code cave of
   // an already-loaded module, and flips the object's vptr from outside.  That is
   // install_context_capture, so it is the default now; the prologue route stays
   // available behind prismshade-inline-om.flag for comparing the two.
   const bool inlineOm = (argument.bodyStage == 23 || argument.bodyStage == 24)
      && flag_file_present(L"prismshade-inline-om.flag");
   if (inlineOm) {
      log("MANUALMAP inline-om route: capture install skipped, entry patched by the stub\n");
      // The word lived inside install_context_capture, which this route skips, so
      // the stub never saw it and patched nothing.  It is written here instead.
      if (argument.bridgeBase != 0) {
         DWORD64 wantInline = 1;
         const BOOL wrote = WriteProcessMemory(process,
            reinterpret_cast<void *>(static_cast<std::uintptr_t>(argument.bridgeBase)
               + ::psbridge::kBisectInlineOm),
            &wantInline, sizeof(wantInline), nullptr);
         log("MANUALMAP inline-om word written=%d error=%lu\n",
            wrote ? 1 : 0, wrote ? 0UL : GetLastError());
      }
   }
   // Depth relink: the capture slot is what turns a live OM call into a depth
   // sample, and every route that lives past its entry needs it - gating it on
   // cloneSkipped meant the relay route never installed one.
    const bool captureDisarmed = flag_file_present(L"no-capture.txt");
    if (captureDisarmed) {
       log("MANUALMAP capture disarmed: the vptr flip is the measured killer on this client\n");
    } else if (entryResult == ERROR_SUCCESS && start && !inlineOm
       && (argument.bodyStage == 23 || argument.bodyStage == 24)) {
      if (!install_context_capture(process, targetPid, argument.bridgeBase))
         log("MANUALMAP capture not-installed\n");
   }
   // The clone exists to carry a table copy for the flip route.  On the inline
   // route nothing reads it, and every live run still allocated it and wrote a
   // thunk into it - a write into the client nothing needs.
   if (entryResult == ERROR_SUCCESS && start && argument.swapchainObject != 0
       && !cloneSkipped && !inlineOm
       && (argument.bodyStage == 18 || argument.bodyStage == 19
           || argument.bodyStage == 20 || argument.bodyStage == 21
          || argument.bodyStage == 22 || argument.bodyStage == 23
          || argument.bodyStage == 24)) {
      {
         DWORD64 detour = 0;
         const auto bridgeAddress = reinterpret_cast<LPCVOID>(
            static_cast<std::uintptr_t>(argument.bridgeBase) + 0x300);
         if (argument.bridgeBase != 0)
            ReadProcessMemory(process, bridgeAddress, &detour, sizeof(detour), nullptr);
         // 0x300 is the Present thunk slot and the relay route never writes it: the
         // detour lives in the relay record (sequence, trampoline, entry, detour at
         // +24).  Reading only 0x300 is why a run whose probe printed a live detour
         // one line earlier still logged `table-swap no-detour` and swapped nothing.
         if (detour == 0 && argument.bridgeBase != 0) {
            BridgeRelayImage relay{};
            if (read_remote(process,
                   reinterpret_cast<const void *>(static_cast<std::uintptr_t>(
                      argument.bridgeBase) + BridgeRelayOffset),
                   &relay, sizeof(relay))
                && relay.sequence != 0 && (relay.sequence & 1) == 0 && relay.detour != 0) {
               detour = relay.detour;
               log("MANUALMAP detour-from-relay=0x%llx seq=%llu\n",
                  static_cast<unsigned long long>(detour),
                  static_cast<unsigned long long>(relay.sequence));
            }
         }
         if (detour != 0) {
            void *table = nullptr;
            if (ReadProcessMemory(process,
                   reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(argument.swapchainObject)),
                   &table, sizeof(table), nullptr) && table != nullptr) {
               constexpr std::size_t kEntries = 64;   // Present is slot 8; 64 covers IDXGISwapChain
               DWORD64 entries[kEntries]{};
               if (argument.bodyStage >= 20) {
                  // Reference shape: the entry the chain calls lives in a code cave
                  // inside a loaded module (image code, RX), the clone is a plain
                  // data page, and the object's vptr is pointed one qword in so the
                  // RTTI/COL slot below it is preserved byte for byte.
                  DWORD64 thunk = 0;
                  DWORD64 caveBase = 0;
                  if (!install_cave_thunk(process, targetPid, detour, &thunk, &caveBase)) {
                     log("MANUALMAP slot-patch cave-missing\n");
                  } else {
                     log("MANUALMAP col-clone cave=0x%llx module=0x%llx thunk=0x%llx\n",
                        static_cast<unsigned long long>(thunk),
                        static_cast<unsigned long long>(caveBase),
                        static_cast<unsigned long long>(thunk));
                     // A table can carry dxgi!Present in slot 8 and still belong
                     // to an object the client never calls through, so the pick
                     // is a coin flip per boot.  Flip each candidate and watch
                     // the marker: the first one that receives frames is the
                     // real chain, and every dead one is put back untouched.
                     std::size_t probeCount = 0;
                     DWORD64 probeOrder[8]{};
                     for (std::size_t i = 0; i < g_candidateCount && i < 8; ++i)
                        probeOrder[probeCount++] = g_candidateObjects[i];
                     if (probeCount == 0 && argument.swapchainObject != 0)
                        probeOrder[probeCount++] = argument.swapchainObject;
                     bool livePicked = false;
                     for (std::size_t pick = 0; pick < probeCount; ++pick) {
                     void *probeTable = nullptr;
                     if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(
                            static_cast<std::uintptr_t>(probeOrder[pick])),
                            &probeTable, sizeof(probeTable), nullptr)
                         || probeTable == nullptr)
                        continue;
                     DWORD64 column = 0;
                     const DWORD64 vptr = static_cast<DWORD64>(
                        reinterpret_cast<std::uintptr_t>(probeTable));
                     ReadProcessMemory(process, reinterpret_cast<LPCVOID>(
                        static_cast<std::uintptr_t>(vptr - 8)), &column, sizeof(column), nullptr);
                     constexpr std::size_t kCloneEntries = 64;
                     DWORD64 original[kCloneEntries]{};
                     log("MANUALMAP col-clone reading vptr=0x%llx\n",
                        static_cast<unsigned long long>(vptr));
                     if (ReadProcessMemory(process, probeTable, original, sizeof(original), nullptr)) {
                        auto *clone = static_cast<DWORD64 *>(VirtualAllocEx(process, nullptr,
                           sizeof(DWORD64) + sizeof(original), MEM_COMMIT | MEM_RESERVE,
                           PAGE_READWRITE));
                        log("MANUALMAP col-clone alloc=0x%llx\n",
                           static_cast<unsigned long long>(
                              reinterpret_cast<std::uintptr_t>(clone)));
                        // The clone is built in local memory and written in one
                        // call: `clone` is a remote address and must never be
                        // dereferenced here.
                        std::vector<DWORD64> staged(1 + kCloneEntries, 0);
                        staged[0] = column;                      // the qword below the vptr
                        std::memcpy(staged.data() + 1, original, sizeof(original));
                        staged[1 + 8] = thunk;                   // Present, now image code
                        if (clone != nullptr
                            && WriteProcessMemory(process, clone, staged.data(),
                                  staged.size() * sizeof(DWORD64), nullptr)) {
                           auto *redirected = reinterpret_cast<void *>(clone + 1);
                           // The object's own first qword is the vptr to replace;
                           // `table` is that vptr's value, and writing there would
                           // scribble on dxgi's table instead of redirecting.
                           if (WriteProcessMemory(process,
                                  reinterpret_cast<void *>(
                                     static_cast<std::uintptr_t>(probeOrder[pick])),
                                  &redirected, sizeof(redirected), nullptr)) {
                              log("MANUALMAP col-clone object=0x%llx vptr=0x%llx clone=0x%llx cave=0x%llx thunk=0x%llx module=0x%llx\n",
                                 static_cast<unsigned long long>(probeOrder[pick]),
                                 static_cast<unsigned long long>(vptr),
                                 static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(clone)),
                                 static_cast<unsigned long long>(thunk),
                                 static_cast<unsigned long long>(thunk),
                                 static_cast<unsigned long long>(caveBase));
                              // Did the frames actually come through the new
                              // entry?  The marker is bumped before any work, so
                              // a flat counter means the chain never called it.
                              DWORD64 seen = 0;
                              DWORD stageSeen = finalStage;
                              for (int tick = 0; tick < 30; ++tick) {
                                 DWORD64 now = 0;
                                 DWORD runtimeStage = 0;
                                 if (payload != nullptr
                                     && ReadProcessMemory(process,
                                           reinterpret_cast<const std::uint8_t *>(payload)
                                              + offsetof(ManualMapArg, stage),
                                           &runtimeStage, sizeof(runtimeStage), nullptr)
                                     && runtimeStage != stageSeen) {
                                    stageSeen = runtimeStage;
                                    log("MANUALMAP detour-stage=%lu t=%dms\n",
                                       static_cast<unsigned long>(runtimeStage), tick * 100);
                                 }
                                 if (argument.bridgeBase != 0
                                     && ReadProcessMemory(process,
                                           reinterpret_cast<LPCVOID>(
                                              static_cast<std::uintptr_t>(argument.bridgeBase)
                                              + 0x3F8),
                                           &now, sizeof(now), nullptr)
                                     && now != seen) {
                                    seen = now;
                                    log("MANUALMAP detour-entries=%llu t=%dms\n",
                                       static_cast<unsigned long long>(now), tick * 100);
                                 }
                                 Sleep(100);
                              }
                              if (seen == 0) {
                                 // A flat marker is not proof of a dead candidate:
                                 // an unfocused or still-loading client presents
                                 // nothing, and every candidate reads flat.  The
                                 // table itself still says which object is the
                                 // chain - slot 8 pointing at dxgi!Present - so
                                 // that one is kept and the marker decides once
                                 // frames come back.  Reverting it here is what
                                 // left the last boot with no detour at all.
                                 const bool structural = original[8] == argument.hookTargets[0];
                                 if (structural) {
                                    argument.swapchainObject = probeOrder[pick];
                                    livePicked = true;
                                    log("MANUALMAP col-clone kept index=%zu object=0x%llx reason=structural\n",
                                       pick,
                                       static_cast<unsigned long long>(probeOrder[pick]));
                                    // Keeping the clone skips the live branch below,
                                    // and the capture slot lives there.  Without
                                    // this the session keeps its detour and never
                                    // installs the slot that feeds depth - which is
                                    // exactly how the 31144 run ended at stage 8.
                                    if (argument.bodyStage >= 23 && argument.bodyStage <= 24
                                        && !inlineOm) {
                                       if (!install_context_capture(process, targetPid,
                                              argument.bridgeBase))
                                          log("MANUALMAP capture not-installed\n");
                                    }
                                    break;
                                 }
                                 // Nothing called the new entry, so this was
                                 // never the presenting chain: restore the
                                 // object's own table and drop the clone.
                                 const DWORD64 restoredVptr = vptr;
                                 WriteProcessMemory(process,
                                    reinterpret_cast<void *>(
                                       static_cast<std::uintptr_t>(probeOrder[pick])),
                                    &restoredVptr, sizeof(restoredVptr), nullptr);
                                 if (clone != nullptr)
                                    VirtualFreeEx(process, clone, 0, MEM_RELEASE);
                                 log("MANUALMAP col-clone dead index=%zu object=0x%llx\n",
                                    pick,
                                    static_cast<unsigned long long>(probeOrder[pick]));
                              } else {
                                 argument.swapchainObject = probeOrder[pick];
                                 livePicked = true;
                                 log("MANUALMAP col-clone live index=%zu object=0x%llx entries=%llu\n",
                                    pick,
                                    static_cast<unsigned long long>(probeOrder[pick]),
                                    static_cast<unsigned long long>(seen));
                                 // Frames are coming through the clone, so the
                                 // capture slot goes on next: same clone shape,
                                 // same cave tactic, on the immediate context the
                                 // runtime resolved for itself.
                                 // Only the capture modes ask for it: 20/21/22 keep
                                 // the shape they were measured with, so a
                                 // regression here cannot be confused with one
                                 // there.
                                 if (argument.bodyStage >= 23 && argument.bodyStage <= 24
                                     && !inlineOm) {
                                    if (!install_context_capture(process, targetPid,
                                           argument.bridgeBase))
                                       log("MANUALMAP capture not-installed\n");
                                 }
                              }
                           } else {
                              log("MANUALMAP col-clone flip-failed error=%lu\n", GetLastError());
                           }
                        } else {
                           log("MANUALMAP col-clone alloc-failed error=%lu\n", GetLastError());
                        }
                     } else {
                        log("MANUALMAP col-clone read-failed error=%lu\n", GetLastError());
                     }
                     if (livePicked) break;
                     }
                     if (!livePicked)
                        log("MANUALMAP col-clone no-live-candidate tried=%zu\n", probeCount);
                  }
               } else if (argument.bodyStage == 19) {
                  // In-place slot patch.  The object's own pointer stays exactly
                  // as the client set it, so a check on the pointer sees nothing;
                  // only one entry of the module's table changes, and that page's
                  // protection is flipped from outside, never from in-image code.
                  auto *slot = reinterpret_cast<void *>(
                     static_cast<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(table))
                     + 8 * sizeof(void *));
                  DWORD oldProtect = 0;
                  if (VirtualProtectEx(process, slot, sizeof(void *), PAGE_READWRITE, &oldProtect)
                      && WriteProcessMemory(process, slot, &detour, sizeof(detour), nullptr)) {
                     DWORD restored = 0;
                     VirtualProtectEx(process, slot, sizeof(void *), oldProtect, &restored);
                     log("MANUALMAP slot-patch table=0x%llx slot=0x%llx detour=0x%llx old=0x%lx\n",
                        static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(table)),
                        static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(slot)),
                        static_cast<unsigned long long>(detour),
                        static_cast<unsigned long>(oldProtect));
                  } else {
                     log("MANUALMAP slot-patch failed error=%lu\n", GetLastError());
                  }
               } else if (ReadProcessMemory(process, table, entries, sizeof(entries), nullptr)) {
                  // A null slot is a live crash: the client's next Present reads
                  // entry 8 and jumps to zero, and the whole session dies with
                  // 0xC0000005.  The relay probe in this same run reported
                  // bytes=0 steps=0 tramp=0 - the detour was never resolved - and
                  // the swap went in anyway.  Refuse instead of publishing a hole.
                  if (detour == 0) {
                     log("MANUALMAP table-swap refused detour=0 (relay incomplete)\n");
                  } else {
                  entries[8] = detour;
                  auto *copy = static_cast<DWORD64 *>(VirtualAllocEx(process, nullptr,
                     sizeof(entries), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
                  if (copy != nullptr
                      && WriteProcessMemory(process, copy, entries, sizeof(entries), nullptr)) {
                     if (WriteProcessMemory(process,
                            reinterpret_cast<void *>(
                               static_cast<std::uintptr_t>(argument.swapchainObject)),
                            &copy, sizeof(copy), nullptr))
                        log("MANUALMAP table-swap object=0x%llx table=0x%llx copy=0x%llx slot8=0x%llx\n",
                           static_cast<unsigned long long>(argument.swapchainObject),
                           static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(table)),
                           static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(copy)),
                           static_cast<unsigned long long>(detour));
                     else
                        log("MANUALMAP table-swap flip-failed error=%lu\n", GetLastError());
                  } else {
                     log("MANUALMAP table-swap write-failed error=%lu\n", GetLastError());
                  }
                  }
               } else {
                  log("MANUALMAP table-swap read-failed error=%lu\n", GetLastError());
               }
            } else {
               log("MANUALMAP table-swap object-unreadable error=%lu\n", GetLastError());
            }
         } else {
            log("MANUALMAP table-swap no-detour\n");
         }
      }
   }

   // Nothing reads the stub, argument or control page after this point - but
   // the thread-pool dispatch leaves a worker parked on the stub's final
   // `jmp $`.  Re-protecting that page to PAGE_READWRITE under a running thread
   // faults on the next instruction fetch and takes the target down after a
   // clean entry return (observed: entry-result 50, then 0xc0000005).  The
   // slack stays mapped and executable; it carries no handles or secrets.
   static volatile LONG kClearSlackAfterEntry = 0;
   if (kClearSlackAfterEntry) {
      std::vector<std::uint8_t> cleared(kSlackSize, 0);
      if (protect_remote(process, stubPage, kSlackSize, PAGE_READWRITE)) {
         write_remote(process, stubPage, cleared.data(), cleared.size());
      }
   }

   if (entryResult != ERROR_SUCCESS) {
      log("MANUALMAP entry-failed result=%lu\n", entryResult);
      // The stub and payload are inside the view; drop the whole thing so a
      // failed start does not leave an inert unknown image resident.
      // The thread-pool dispatch parks a worker on the stub's final `jmp $`,
      // and that stub lives inside this view: unmapping faults on the worker's
      // next instruction fetch and takes the target down after a clean entry
      // return (observed: entry-result 50, then 0xc0000005).  A failed start
      // stays resident and inert instead.
      static volatile LONG kDropViewOnFailure = 0;
      if (kDropViewOnFailure && mappedNow) VirtualFreeEx(process, remoteBase, 0, MEM_RELEASE);
      return false;
   }

   if (start) {
      // Remember the base for a later stop, tagged with the creation time so a
      // recycled pid cannot redirect a stop into an unrelated process.
      remoteBases[targetPid] = CachedBase{
         reinterpret_cast<std::uintptr_t>(remoteBase), process_creation_time(targetPid)};
   } else {
      // Stop is the end of the mapping's life: forget the cache and drop the
      // view so nothing executable lingers in the target.
      remoteBases.erase(targetPid);
      if (!mappedNow) VirtualFreeEx(process, remoteBase, 0, MEM_RELEASE);
   }

   const std::uint64_t creation = process_creation_time(targetPid);
   if (start) progressWords[targetPid] = CachedBase{
      reinterpret_cast<std::uintptr_t>(payload) + offsetof(ManualMapArg, stage), creation};
   else progressWords.erase(targetPid);
   if (start && argument.bridgeBase != 0)
      bridgePages[targetPid] = BridgePage{static_cast<std::uintptr_t>(argument.bridgeBase),
         static_cast<DWORD>(argument.bridgeSize), creation};
   else
      bridgePages.erase(targetPid);
   // Harden the mapped image: the headers are what YARA rules match on - MZ, the PE
   // signature, the section table - and after the entry has run nobody needs them.
   if (mappedNow && remoteBase != nullptr && argument.excDirRva != 0) {
      DWORD headersProtect = 0;
      if (protect_remote(process, remoteBase, 0x1000, PAGE_READWRITE, &headersProtect)) {
         std::vector<unsigned char> zeros(0x1000, 0);
         const bool wiped = write_remote(process, remoteBase, zeros.data(), zeros.size());
         protect_remote(process, remoteBase, 0x1000, PAGE_READONLY, &headersProtect);
         log("MANUALMAP headers-wiped ok=%u", wiped ? 1U : 0U);
      }
   }
   log("MANUALMAP complete remote-base=%p\n", remoteBase);
   return true;
}

} // namespace

bool manual_map_rehunt(DWORD pid, DWORD waitMs)
{
   if (pid == 0) return false;
   Handle process(nt::open_process(pid,
      PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_QUERY_INFORMATION));
   if (!process) { log("MANUALMAP rehunt open-failed pid=%lu err=%lu\n", pid, GetLastError()); return false; }

   // The producer publishes its detour when it runs; wait for that before anything.
   wchar_t name[96]{};
   swprintf_s(name, L"Local\\PrismShadeRehunt-%lu", static_cast<unsigned long>(pid));
   HANDLE section = nullptr;
   for (int attempt = 0; attempt < 40 && section == nullptr; ++attempt) {
      section = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
      if (section == nullptr) Sleep(500);
   }
   if (section == nullptr) { log("MANUALMAP rehunt no-section pid=%lu\n", pid); return false; }
   std::uint64_t record[2]{};
   const void *view = MapViewOfFile(section, FILE_MAP_READ, 0, 0, 4096);
   if (view == nullptr) { CloseHandle(section); log("MANUALMAP rehunt no-view\n"); return false; }
   std::memcpy(record, view, sizeof(record));
   UnmapViewOfFile(view);
   CloseHandle(section);
   const DWORD64 entry = record[0];
   const DWORD64 detour = record[1];
   if (entry == 0 || detour == 0) {
      log("MANUALMAP rehunt empty entry=0x%llx detour=0x%llx\n",
         static_cast<unsigned long long>(entry), static_cast<unsigned long long>(detour));
      return false;
   }

   // The renderer context does not exist at map time; by now it should.
   Sleep(waitMs);
   const DWORD64 clientD3d11 = remote_module_base(pid, L"d3d11.dll");
   if (clientD3d11 == 0) { log("MANUALMAP rehunt no-d3d11\n"); return false; }
   DWORD64 objects[32]{};
   const std::size_t count = scan_context_objects(process.get(), clientD3d11, 0x200000,
      0, entry, objects, 32);
   log("MANUALMAP rehunt objects=%llu detour=0x%llx\n",
      static_cast<unsigned long long>(count), static_cast<unsigned long long>(detour));
   if (count == 0) return false;

   DWORD64 table = 0;
   if (!read_remote(process.get(), reinterpret_cast<const void *>(
         static_cast<std::uintptr_t>(objects[0])), &table, sizeof(table)) || table == 0) return false;
   DWORD64 entries[160]{};
   SIZE_T got = 0;
   if (!ReadProcessMemory(process.get(), reinterpret_cast<LPCVOID>(table), entries,
         sizeof(entries), &got) || got < 54 * sizeof(DWORD64)) {
      log("MANUALMAP rehunt table-read-failed\n");
      return false;
   }
   entries[53] = detour;
   auto *clone = VirtualAllocEx(process.get(), nullptr, 4096, MEM_COMMIT | MEM_RESERVE,
      PAGE_READWRITE);
   if (clone == nullptr) { log("MANUALMAP rehunt alloc-failed\n"); return false; }
   if (!write_remote(process.get(), clone, entries, sizeof(entries))) {
      log("MANUALMAP rehunt clone-write-failed\n");
      return false;
   }
   const DWORD64 cloneAddress = reinterpret_cast<DWORD64>(clone);
   std::size_t patched = 0;
   for (std::size_t i = 0; i < count; ++i) {
      DWORD old = 0;
      if (!protect_remote(process.get(), reinterpret_cast<void *>(
            static_cast<std::uintptr_t>(objects[i])), 8, PAGE_READWRITE, &old)) continue;
      if (write_remote(process.get(), reinterpret_cast<void *>(
            static_cast<std::uintptr_t>(objects[i])), &cloneAddress, 8)) ++patched;
   }
   log("MANUALMAP rehunt patched=%llu clone=0x%llx\n",
      static_cast<unsigned long long>(patched), static_cast<unsigned long long>(cloneAddress));
   return patched > 0;
}

bool manual_map_arm_break(DWORD pid, DWORD waitMs)
{
   if (pid == 0) return false;
   Handle process(nt::open_process(pid, PROCESS_QUERY_INFORMATION));
   if (!process) { log("MANUALMAP arm open-failed pid=%lu\n", pid); return false; }

   wchar_t name[96]{};
   swprintf_s(name, L"Local\\PrismShadeBreak-%lu", static_cast<unsigned long>(pid));
   HANDLE section = nullptr;
   for (int attempt = 0; attempt < 60 && section == nullptr; ++attempt) {
      section = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
      if (section == nullptr) Sleep(500);
   }
   if (section == nullptr) { log("MANUALMAP arm no-section\n"); return false; }
   std::uint64_t target = 0;
   const void *view = MapViewOfFile(section, FILE_MAP_READ, 0, 0, 4096);
   if (view == nullptr) { CloseHandle(section); return false; }
   std::memcpy(&target, view, sizeof(target));
   UnmapViewOfFile(view);
   CloseHandle(section);
   if (target == 0) { log("MANUALMAP arm empty-target\n"); return false; }

   Sleep(waitMs);

   // Only threads caught inside d3d11 are armed.  Suspending every thread at once
   // froze the client until it faulted: a hundred suspensions is a stall the
   // renderer never recovers from.  One context read per thread is cheap, and the
   // render thread is the one sitting in the module we are watching.
   const DWORD64 module = remote_module_base(pid, L"d3d11.dll");
   if (module == 0) { log("MANUALMAP arm no-d3d11\n"); return false; }
   const DWORD64 span = remote_image_size(process.get(), module, 0x200000);
   unsigned armed = 0;
   for (int pass = 0; pass < 20 && armed == 0; ++pass) {
      HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
      if (snapshot == INVALID_HANDLE_VALUE) return false;
      THREADENTRY32 entry{};
      entry.dwSize = sizeof(entry);
      if (Thread32First(snapshot, &entry)) {
         do {
            if (entry.th32OwnerProcessID != pid) continue;
            Handle thread(nt::open_thread(entry.th32ThreadID,
               THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT));
            if (!thread) continue;
            if (SuspendThread(thread.get()) == static_cast<DWORD>(-1)) continue;
            CONTEXT context{};
            context.ContextFlags = CONTEXT_CONTROL | CONTEXT_DEBUG_REGISTERS;
            bool inside = false;
            if (GetThreadContext(thread.get(), &context)) {
               inside = context.Rip >= module && context.Rip < module + span;
               if (inside) {
                  context.Dr0 = target;
                  context.Dr7 = (context.Dr7 & ~static_cast<DWORD64>(0xF0003)) | 0x1;
                  if (SetThreadContext(thread.get(), &context)) {
                     ++armed;
                     log("MANUALMAP arm thread=%lu rip=0x%llx\n",
                        static_cast<unsigned long>(entry.th32ThreadID),
                        static_cast<unsigned long long>(context.Rip));
                  }
               }
            }
            ResumeThread(thread.get());
            if (inside) break;
         } while (Thread32Next(snapshot, &entry));
      }
      CloseHandle(snapshot);
      if (armed == 0) Sleep(100);
   }
   log("MANUALMAP arm target=0x%llx threads=%u\n",
      static_cast<unsigned long long>(target), armed);
   return armed > 0;
}

bool manual_map_load_library(DWORD pid, const std::filesystem::path &dllPath,
   std::uintptr_t *outBase)
{
   if (pid == 0) return false;
   // PROCESS_DUP_HANDLE is what the pool dispatch needs: it duplicates one of the
   // client's own completion-port handles, and without the right every duplicate is
   // refused, which the dispatch used to report as "no port".
   Handle process(nt::open_process(pid, PROCESS_VM_OPERATION | PROCESS_VM_READ
      | PROCESS_VM_WRITE | PROCESS_CREATE_THREAD | PROCESS_DUP_HANDLE
      | PROCESS_QUERY_INFORMATION));
   if (!process) { log("MANUALMAP loadlib open-failed pid=%lu err=%lu\n", pid, GetLastError()); return false; }

   const DWORD64 kernel32 = remote_module_base(pid, L"kernel32.dll");
   const DWORD64 winsta = remote_module_base(pid, L"winsta.dll");
   if (kernel32 == 0 || winsta == 0) {
      log("MANUALMAP loadlib module-missing kernel32=0x%llx winsta=0x%llx\n",
         static_cast<unsigned long long>(kernel32), static_cast<unsigned long long>(winsta));
      return false;
   }
   DWORD64 loadLibrary = 0;
   if (!remote_export_address(pid, L"kernel32.dll", "LoadLibraryW", &loadLibrary))
      loadLibrary = 0;
   if (loadLibrary == 0) { log("MANUALMAP loadlib no-LoadLibraryW\n"); return false; }

   // The cave has to be padding nobody executes: the second page of winsta is
   // zero in every build seen so far, and a page that is not zero is refused
   // rather than overwritten.
   DWORD64 cave = 0;
   const DWORD64 winstaSpan = remote_image_size(process.get(), winsta, 0x100000);
   for (DWORD64 step = 0x1000; step < winstaSpan && cave == 0; step += 0x1000) {
      unsigned char probe[64]{};
      const DWORD64 candidate = winsta + step;
      if (!read_remote(process.get(), reinterpret_cast<const void *>(
            static_cast<std::uintptr_t>(candidate)), probe, sizeof(probe))) continue;
      bool zero = true;
      for (unsigned char byte : probe) if (byte != 0) { zero = false; break; }
      if (zero) cave = candidate;
   }
   if (cave == 0) { log("MANUALMAP loadlib no-cave\n"); return false; }

   const std::wstring wide = dllPath.wstring();
   const std::size_t dataBytes = (wide.size() + 1) * sizeof(wchar_t);
   auto *data = static_cast<unsigned char *>(VirtualAllocEx(process.get(), nullptr, 0x1000,
      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
   if (data == nullptr) { log("MANUALMAP loadlib data-alloc-failed\n"); return false; }
   if (!write_remote(process.get(), data, wide.c_str(), dataBytes)) return false;

   DWORD old = 0;
   if (!protect_remote(process.get(), reinterpret_cast<void *>(
         static_cast<std::uintptr_t>(cave)), 0x1000, PAGE_EXECUTE_READWRITE, &old)) {
      log("MANUALMAP loadlib cave-protect-failed\n"); return false;
   }

   // The stub written over the client's NtCreateSection hook is put back when
   // this function leaves, whatever path it leaves by.
   struct SectionHookRestore {
      HANDLE process = nullptr;
      std::uint64_t at = 0;
      std::vector<std::uint8_t> bytes;
      std::uint64_t slot = 0;
      std::uint64_t slotTarget = 0;
      ~SectionHookRestore()
      {
         if (slot != 0 && slotTarget != 0 && process != nullptr) {
            DWORD slotPrevious = 0;
            if (protect_remote(process, reinterpret_cast<void *>(
                   static_cast<std::uintptr_t>(slot)), sizeof(slotTarget), PAGE_READWRITE,
                   &slotPrevious)) {
               const bool put = write_remote(process, reinterpret_cast<void *>(
                  static_cast<std::uintptr_t>(slot)), &slotTarget, sizeof(slotTarget));
               DWORD ignored = 0;
               protect_remote(process, reinterpret_cast<void *>(
                  static_cast<std::uintptr_t>(slot)), sizeof(slotTarget), slotPrevious,
                  &ignored);
               log("MANUALMAP loadlib NtCreateSection slot restored=%u\n", put ? 1U : 0U);
            }
         }
         if (at == 0 || process == nullptr || bytes.empty()) return;
         DWORD previous = 0;
         if (!protect_remote(process, reinterpret_cast<void *>(
                static_cast<std::uintptr_t>(at)), bytes.size(),
                PAGE_EXECUTE_READWRITE, &previous))
            return;
         const bool put = write_remote(process, reinterpret_cast<void *>(
            static_cast<std::uintptr_t>(at)), bytes.data(), bytes.size());
         DWORD ignored = 0;
         protect_remote(process, reinterpret_cast<void *>(
            static_cast<std::uintptr_t>(at)), bytes.size(), previous, &ignored);
         log("MANUALMAP loadlib NtCreateSection hook restored=%u\n", put ? 1U : 0U);
      }
   } sectionHook{process.get(), 0, {}, 0, 0};

   // The client hooks NtCreateSection, and a hooked section create is what a module
   // load trips over: the loader gets a status it cannot explain.  Unhooking is a
   // data write from here - the real syscall stub goes back into the thunk the hook
   // installed, and the syscall number is taken from that thunk rather than assumed.
   {
      DWORD64 fn = 0;
      if (remote_export_address(pid, L"ntdll.dll", "NtCreateSection", &fn) && fn != 0) {
         // ntdll's export is a jump thunk on this build (`ff 25 rel32`, logged as
         // ff 25 00 00 00 00 b0 bf).  Following only an E9 inline hook left the
         // thunk itself as the target, so the check below never matched and no
         // unhook was ever applied - the load then died in the hooked path.
         DWORD64 target = fn;
         DWORD64 exportSlot = 0;
         for (int hop = 0; hop < 4; ++hop) {
            unsigned char head[8]{};
            if (!read_remote(process.get(), reinterpret_cast<const void *>(
                  static_cast<std::uintptr_t>(target)), head, 8)) {
               log("MANUALMAP loadlib NtCreateSection hop-read-failed target=0x%llx\n",
                  static_cast<unsigned long long>(target));
               break;
            }
            if (head[0] == 0xE9) {
               std::int32_t rel = 0;
               std::memcpy(&rel, head + 1, 4);
               target = target + 5 + static_cast<std::int64_t>(rel);
               continue;
            }
            if (head[0] == 0xFF && head[1] == 0x25) {
               std::int32_t rel = 0;
               std::memcpy(&rel, head + 2, 4);
               const DWORD64 slot = target + 6 + static_cast<std::int64_t>(rel);
               if (hop == 0) exportSlot = slot;
               DWORD64 dest = 0;
               if (!read_remote(process.get(), reinterpret_cast<const void *>(
                     static_cast<std::uintptr_t>(slot)), &dest, sizeof(dest))
                  || dest == 0 || dest == target)
                  break;
               target = dest;
               continue;
            }
            break;
         }
         log("MANUALMAP loadlib NtCreateSection target=0x%llx\n",
            static_cast<unsigned long long>(target));
         unsigned char body[8]{};
         if (read_remote(process.get(), reinterpret_cast<const void *>(
               static_cast<std::uintptr_t>(target)), body, 8)) {
            std::uint32_t ssn = 0;
            if (body[0] == 0x4C && body[1] == 0x8B && body[2] == 0xD1 && body[3] == 0xB8) {
               std::memcpy(&ssn, body + 4, 4);
               // The number has to be the one this machine's ntdll uses: a stub
               // with any other number issues the wrong syscall from the client.
               std::uint32_t diskSsn = 0;
               const bool known = nt::create_section_ssn(&diskSsn);
               if (!known || ssn != diskSsn) {
                  log("MANUALMAP loadlib NtCreateSection ssn-mismatch body=0x%x disk=0x%x known=%u\n",
                     static_cast<unsigned>(ssn), static_cast<unsigned>(diskSsn),
                     known ? 1U : 0U);
               } else {
                  unsigned char stub12[12] = {0x49, 0x89, 0xCA, 0xB8, 0, 0, 0, 0, 0x0F, 0x05, 0xC3, 0x90};
                  std::memcpy(stub12 + 4, &ssn, 4);
                  std::uint8_t original12[12]{};
                  DWORD oldProtect = 0;
                  if (read_remote(process.get(), reinterpret_cast<const void *>(
                        static_cast<std::uintptr_t>(target)), original12, sizeof(original12))
                     && protect_remote(process.get(), reinterpret_cast<void *>(
                        static_cast<std::uintptr_t>(target)), sizeof(stub12),
                        PAGE_EXECUTE_READWRITE, &oldProtect)) {
                     sectionHook.at = target;
                     sectionHook.bytes.assign(original12, original12 + sizeof(original12));
                     write_remote(process.get(), reinterpret_cast<void *>(
                        static_cast<std::uintptr_t>(target)), stub12, sizeof(stub12));
                     log("MANUALMAP loadlib NtCreateSection unhooked ssn=0x%x\n", ssn);
                  }
               }
            } else {
               log("MANUALMAP loadlib NtCreateSection head=%02x %02x %02x %02x %02x %02x %02x %02x",
                  body[0], body[1], body[2], body[3], body[4], body[5], body[6], body[7]);
            }
         }

         // The code page is not where this build hooks the call: the export is a
         // `ff 25` thunk whose 8-byte slot points at a normal prologue, so the slot
         // was redirected and the syscall stub underneath is untouched.  Rewriting
         // code here would have been writing the client's handler, so the slot is
         // what gets put back - found by scanning the target's ntdll for the stub
         // whose `mov eax, imm32` carries the same syscall number ours does.
         std::uint32_t localSsn = 0;
         bool haveSsn = false;
         const auto *localFn = reinterpret_cast<const std::uint8_t *>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateSection"));
         if (localFn != nullptr) {
            if (localFn[0] == 0xFF && localFn[1] == 0x25) {
               std::int32_t rel = 0;
               std::memcpy(&rel, localFn + 2, 4);
               const std::uint8_t *dest = nullptr;
               std::memcpy(&dest, localFn + 6 + rel, sizeof(dest));
               if (dest != nullptr) localFn = dest;
            }
            if (localFn[0] == 0x4C && localFn[1] == 0x8B && localFn[2] == 0xD1
               && localFn[3] == 0xB8) {
               std::memcpy(&localSsn, localFn + 4, 4);
               haveSsn = true;
            }
         }

         const DWORD64 localStub = haveSsn
            ? static_cast<DWORD64>(reinterpret_cast<std::uintptr_t>(localFn)) : 0;
         DWORD64 realStub = 0;
         const DWORD64 ntdllBase = remote_module_base(pid, L"ntdll.dll");
         const DWORD64 ntdllSize = ntdllBase != 0
            ? remote_image_size(process.get(), ntdllBase, 0x400000) : 0;
         // The client runs the same OS build, so its ntdll carries the same syscall
         // stub at the same RVA; the translation is checked before it is trusted and
         // the scan below is the fallback if the client's copy was relocated or a
         // different file.
         if (localStub != 0 && ntdllBase != 0) {
            const DWORD64 localBase =
               static_cast<DWORD64>(reinterpret_cast<std::uintptr_t>(GetModuleHandleW(L"ntdll.dll")));
            if (localBase != 0) {
               const DWORD64 candidate = ntdllBase + (localStub - localBase);
               unsigned char probe[11]{};
               if (read_remote(process.get(), reinterpret_cast<const void *>(
                     static_cast<std::uintptr_t>(candidate)), probe, sizeof(probe))
                  && probe[0] == 0x4C && probe[1] == 0x8B && probe[2] == 0xD1
                  && probe[3] == 0xB8 && probe[8] == 0x0F && probe[9] == 0x05
                  && probe[10] == 0xC3)
                  realStub = candidate;
            }
         }
         if (haveSsn && realStub == 0 && ntdllSize != 0) {
            std::vector<std::uint8_t> chunk(0x10000);
            for (DWORD64 at = 0; at + 0x1000 < ntdllSize && realStub == 0; at += 0x10000) {
               SIZE_T got = 0;
               if (!ReadProcessMemory(process.get(),
                      reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(ntdllBase + at)),
                      chunk.data(), chunk.size(), &got)
                  || got < 12)
                  continue;
               for (SIZE_T i = 0; i + 11 < got; ++i) {
                  if (chunk[i] != 0x4C || chunk[i + 1] != 0x8B || chunk[i + 2] != 0xD1
                     || chunk[i + 3] != 0xB8)
                     continue;
                  if (std::memcmp(chunk.data() + i + 4, &localSsn, 4) != 0) continue;
                  if (chunk[i + 8] != 0x0F || chunk[i + 9] != 0x05 || chunk[i + 10] != 0xC3)
                     continue;
                  realStub = ntdllBase + at + i;
                  break;
               }
            }
         }

         // The slot comes from the first hop of the walk above, which is the read
         // that is known to have succeeded; re-reading the export here was the
         // thing that reported a zero slot on the 16:33 cell.
         const DWORD64 slot = exportSlot;
         DWORD64 slotTarget = 0;
         if (slot != 0)
            read_remote(process.get(), reinterpret_cast<const void *>(
               static_cast<std::uintptr_t>(slot)), &slotTarget, sizeof(slotTarget));
         if (slot != 0 && realStub != 0 && slotTarget != realStub) {
            DWORD oldSlot = 0;
            if (protect_remote(process.get(), reinterpret_cast<void *>(
                  static_cast<std::uintptr_t>(slot)), sizeof(realStub), PAGE_READWRITE,
                  &oldSlot)) {
               // The original destination goes back when this function leaves:
               // the hook is the client's, not ours to remove.
               sectionHook.slot = slot;
               sectionHook.slotTarget = slotTarget;
               const bool put = write_remote(process.get(), reinterpret_cast<void *>(
                  static_cast<std::uintptr_t>(slot)), &realStub, sizeof(realStub));
               DWORD ignored = 0;
               protect_remote(process.get(), reinterpret_cast<void *>(
                  static_cast<std::uintptr_t>(slot)), sizeof(realStub), oldSlot, &ignored);
               log("MANUALMAP loadlib NtCreateSection thunk slot=0x%llx old=0x%llx new=0x%llx put=%u\n",
                  static_cast<unsigned long long>(slot),
                  static_cast<unsigned long long>(slotTarget),
                  static_cast<unsigned long long>(realStub), put ? 1U : 0U);
            } else {
               log("MANUALMAP loadlib NtCreateSection thunk-protect-failed error=%lu\n",
                  GetLastError());
            }
         } else {
            log("MANUALMAP loadlib NtCreateSection thunk slot=0x%llx old=0x%llx new=0x%llx ssn=0x%x have-ssn=%u fn=0x%llx\n",
               static_cast<unsigned long long>(slot),
               static_cast<unsigned long long>(slotTarget),
               static_cast<unsigned long long>(realStub),
               static_cast<unsigned>(localSsn), haveSsn ? 1U : 0U,
               static_cast<unsigned long long>(fn));
         }
      }
   }

   // A thread we create in this client is accepted and never runs (two shapes,
   // one status: 0xC000071C).  The pool its own process owns does run code, so
   // the load is posted there.  The worker hands the callback the TP_DIRECT itself,
   // not our argument, so LoadLibraryW cannot be the callback: a small cave stub
   // loads the path into RCX itself, bumps a counter so the injector can tell a
   // dispatched completion from a queued one, and jumps to the export.
   const DWORD64 markerAddress = cave + 0x48;
   const DWORD64 resultAddress = cave + 0x50;
   const DWORD64 errorAddress = cave + 0x58;
   const DWORD64 trampoline = cave + 0x60;
   const DWORD64 pathPage = static_cast<DWORD64>(reinterpret_cast<std::uintptr_t>(data));
   DWORD64 getLastError = 0;
   if (!remote_export_address(pid, L"kernel32.dll", "GetLastError", &getLastError)
      || getLastError == 0) {
      log("MANUALMAP loadlib no-GetLastError\n");
      return false;
   }
   std::uint8_t bridge[0x80]{};
   std::size_t used = 0;
   const auto emit_mov = [&bridge, &used](std::uint8_t opcode, DWORD64 value) {
      bridge[used++] = 0x48; bridge[used++] = opcode;
      std::memcpy(bridge + used, &value, sizeof(value)); used += sizeof(value);
   };
   emit_mov(0xB8, markerAddress);                                     // mov rax, marker
   bridge[used++] = 0xF0; bridge[used++] = 0xFF; bridge[used++] = 0x00; // lock inc dword [rax]
   emit_mov(0xB9, pathPage);                                          // mov rcx, path
   emit_mov(0xB8, loadLibrary);                                       // mov rax, LoadLibraryW
   bridge[used++] = 0x48; bridge[used++] = 0x83; bridge[used++] = 0xEC; bridge[used++] = 0x08;
   bridge[used++] = 0xFF; bridge[used++] = 0xD0;                       // call rax
   bridge[used++] = 0x48; bridge[used++] = 0x83; bridge[used++] = 0xC4; bridge[used++] = 0x08;
   emit_mov(0xBA, resultAddress);                                     // mov rdx, result
   bridge[used++] = 0x48; bridge[used++] = 0x89; bridge[used++] = 0x02; // mov [rdx], rax
   emit_mov(0xB8, getLastError);                                      // mov rax, GetLastError
   bridge[used++] = 0x48; bridge[used++] = 0x83; bridge[used++] = 0xEC; bridge[used++] = 0x08;
   bridge[used++] = 0xFF; bridge[used++] = 0xD0;
   bridge[used++] = 0x48; bridge[used++] = 0x83; bridge[used++] = 0xC4; bridge[used++] = 0x08;
   emit_mov(0xBA, errorAddress);                                      // mov rdx, error
   bridge[used++] = 0x89; bridge[used++] = 0x02;                       // mov [rdx], eax
   bridge[used++] = 0xC3;                                             // ret back to the pool
   std::uint32_t zero32 = 0;
   if (!write_remote(process.get(), reinterpret_cast<void *>(
         static_cast<std::uintptr_t>(markerAddress)), &zero32, sizeof(zero32))
      || !write_remote(process.get(), reinterpret_cast<void *>(
            static_cast<std::uintptr_t>(resultAddress)), &zero32, sizeof(zero32))
      || !write_remote(process.get(), reinterpret_cast<void *>(
            static_cast<std::uintptr_t>(errorAddress)), &zero32, sizeof(zero32))
      || !write_remote(process.get(), reinterpret_cast<void *>(
            static_cast<std::uintptr_t>(trampoline)), bridge, used)) {
      log("MANUALMAP loadlib bridge-write-failed error=%lu\n", GetLastError());
      return false;
   }
   const bool posted = dispatch_via_thread_pool(process.get(), pid,
      reinterpret_cast<void *>(static_cast<std::uintptr_t>(trampoline)), cave,
      static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(data)));
   log("MANUALMAP loadlib pool-posted=%u stage=%s\n", posted ? 1U : 0U, dispatch_stage());
   if (!posted) { log("MANUALMAP loadlib pool-failed\n"); return false; }
   // The pool owns the return value, so the module list is the evidence: wait for
   // the name to appear rather than trusting a status.
   std::uintptr_t loaded = 0;
   for (int attempt = 0; attempt < 40 && loaded == 0; ++attempt) {
      Sleep(100);
      loaded = static_cast<std::uintptr_t>(remote_module_base(pid, L"graphics_cache.dll"));
   }
   std::uint64_t loadResult = 0;
   std::uint32_t loadError = 0;
   read_remote(process.get(), reinterpret_cast<const void *>(
      static_cast<std::uintptr_t>(resultAddress)), &loadResult, sizeof(loadResult));
   read_remote(process.get(), reinterpret_cast<const void *>(
      static_cast<std::uintptr_t>(errorAddress)), &loadError, sizeof(loadError));
   log("MANUALMAP loadlib cave=0x%llx result=0x%llx error=%lu module=0x%llx\n",
      static_cast<unsigned long long>(cave), static_cast<unsigned long long>(loadResult),
      static_cast<unsigned long>(loadError), static_cast<unsigned long long>(loaded));
   if (outBase != nullptr) *outBase = loaded;

   // ── bring-up ───────────────────────────────────────────────────────────────
   // A loaded module whose DllMain does nothing publishes no depth: the loader
   // route used to leave exactly that in the client.  The stub's entry is the
   // same one the mapper calls, so the argument page and the bridge page are
   // built here and the entry is started at the export.  The bridge address goes
   // into a file, because the host is a different process and cannot see this
   // map's address space.
   if (loaded != 0) manual_map_bringup_stub(pid);
   return loaded != 0;
}

// Writes the dumped VisualEngine pointer RVA into a freshly allocated bridge
// page.  Both bring-up routes allocate their own page, so both call this before
// the stub starts reading the camera block.
static void deliver_visual_engine_rva(HANDLE process, std::uint8_t *bridge, DWORD pid)
{
   if (process == nullptr || bridge == nullptr) return;
   wchar_t offsetsPath[MAX_PATH * 2]{};
   const DWORD length = GetEnvironmentVariableW(L"PRISMSHADE_OFFSETS",
      offsetsPath, MAX_PATH * 2);
   if (length == 0 || length >= MAX_PATH * 2) return;
   OffsetDump loaded{};
   std::wstring error;
   if (!load_offsets(std::filesystem::path(offsetsPath), &loaded, &error)) return;
   if (!offsets_complete(loaded) || !offsets_match_build(loaded, pid)) return;
   const std::uint64_t rva = loaded.visualEngineRva;
   const std::uint64_t viewMatrix = loaded.visualEngineViewMatrix;
   if (write_remote(process, bridge + ::psbridge::kVisualEngineRva, &rva, sizeof(rva))
       && write_remote(process, bridge + ::psbridge::kVisualEngineViewMatrix,
             &viewMatrix, sizeof(viewMatrix))) {
      log("MANUALMAP visual-engine-rva delivered=0x%llx view-matrix=0x%llx\n",
         static_cast<unsigned long long>(rva),
         static_cast<unsigned long long>(viewMatrix));
   }
}

// The stub's own entry, called after any delivery that leaves a real module in the
// client.  Shared by the cave loader and the loader route so both bring the depth
// publisher up the same way, and both leave the bridge address where the host can
// find it.
bool manual_map_bringup_stub(DWORD pid)
{
   wchar_t bringText[8]{};
   const DWORD bringGot = GetEnvironmentVariableW(L"PRISMSHADE_BRINGUP", bringText, 8);
   if (bringGot == 0 || bringText[0] != L'1') return false;
   Handle process(nt::open_process(pid, PROCESS_VM_OPERATION | PROCESS_VM_READ
      | PROCESS_VM_WRITE | PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION));
   if (!process) { log("MANUALMAP bringup open-failed pid=%lu\n", pid); return false; }
   {
         std::uint64_t swapchain = 0;
         const bool haveChain = manual_map_find_swapchain(pid, &swapchain);
         auto *bridge = static_cast<std::uint8_t *>(VirtualAllocEx(process.get(), nullptr,
            kBridgeBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
         auto *argPage = static_cast<ManualMapArg *>(VirtualAllocEx(process.get(), nullptr,
            sizeof(ManualMapArg), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
         if (bridge != nullptr && argPage != nullptr && haveChain) {
            const std::uint64_t bridgeKey = (GetTickCount64()
               ^ (static_cast<std::uint64_t>(pid) << 32)
               ^ reinterpret_cast<std::uint64_t>(bridge)) | 1;
            write_remote(process.get(), bridge + BridgeKeyOffset, &bridgeKey, sizeof(bridgeKey));
            deliver_visual_engine_rva(process.get(), bridge, pid);
            ManualMapArg argument{};
            argument.structSize = sizeof(ManualMapArg);
            argument.bridgeBase = reinterpret_cast<DWORD64>(bridge);
            argument.bridgeSize = kBridgeBytes;
            argument.swapchainObject = swapchain;
            argument.patchSwapchain = 1;
            argument.sampleOnPresent = 1;
            argument.bodyStage = 24;
            argument.bringUp = 1;
            if (write_remote(process.get(), argPage, &argument, sizeof(argument))) {
               DWORD64 entry = 0;
               if (remote_export_address(pid, L"graphics_cache.dll",
                     "DxCacheStartThread", &entry) && entry != 0) {
                  Handle bringThread(CreateRemoteThread(process.get(), nullptr, 0,
                     reinterpret_cast<LPTHREAD_START_ROUTINE>(
                        static_cast<std::uintptr_t>(entry)),
                     argPage, 0, nullptr));
                  if (bringThread) WaitForSingleObject(bringThread.get(), 8000);
                  log("MANUALMAP loadlib bring-up entry=0x%llx chain=0x%llx bridge=0x%llx\n",
                     static_cast<unsigned long long>(entry),
                     static_cast<unsigned long long>(swapchain),
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(bridge)));
               } else {
                  log("MANUALMAP loadlib bring-up no-export\n");
                  VirtualFreeEx(process.get(), bridge, 0, MEM_RELEASE);
                  VirtualFreeEx(process.get(), argPage, 0, MEM_RELEASE);
                  return false;
               }
            } else {
               log("MANUALMAP loadlib bring-up arg-write-failed\n");
               VirtualFreeEx(process.get(), bridge, 0, MEM_RELEASE);
               VirtualFreeEx(process.get(), argPage, 0, MEM_RELEASE);
               return false;
            }
            // The host resolves the bridge through this file: the mapper's own
            // table only exists in the process that did the map.
            if (!write_bridge_handoff(pid, reinterpret_cast<std::uintptr_t>(bridge),
                   kBridgeBytes, 0))
               log("MANUALMAP loadlib bridge-handoff-write-failed\n");
         } else {
            log("MANUALMAP loadlib bring-up refused chain=%u bridge=%p arg=%p\n",
               haveChain ? 1U : 0U, reinterpret_cast<void *>(bridge),
               reinterpret_cast<void *>(argPage));
            if (bridge != nullptr) VirtualFreeEx(process.get(), bridge, 0, MEM_RELEASE);
            if (argPage != nullptr) VirtualFreeEx(process.get(), argPage, 0, MEM_RELEASE);
            return false;
         }
         return true;
   }
}
namespace {
using NtCreateSectionFn = LONG(NTAPI *)(HANDLE *, unsigned long, void *, long long *,
   unsigned long, unsigned long, HANDLE);
// ZeroBits, CommitSize and ViewSize are ULONG_PTR / SIZE_T: 64-bit on x64.  Declared
// as unsigned long they still occupy a register, but the kernel reads eight bytes
// from &ViewSize, so a 4-byte zero followed by stack garbage reads as a view larger
// than the section - STATUS_INVALID_VIEW_SIZE (0xC000001F) on every attempt.
using NtMapViewOfSectionFn = LONG(NTAPI *)(HANDLE, HANDLE, void **, std::uintptr_t,
   std::size_t, long long *, std::size_t *, unsigned long, unsigned long,
   unsigned long);
}

bool manual_map_section(DWORD pid, const std::filesystem::path &dllPath,
   std::uintptr_t *outBase)
{
   if (pid == 0) return false;
   const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
   auto createSection = reinterpret_cast<NtCreateSectionFn>(
      GetProcAddress(ntdll, "NtCreateSection"));
   auto mapView = reinterpret_cast<NtMapViewOfSectionFn>(
      GetProcAddress(ntdll, "NtMapViewOfSection"));
   if (createSection == nullptr || mapView == nullptr) return false;

   // The section is ours, made from the file in this process.  SEC_IMAGE makes the
   // kernel lay the headers and the sections out for a real image.
   // An executable image section needs execute access on the file as well as
   // read, otherwise NtCreateSection answers STATUS_ACCESS_DENIED (0xC0000022).
   Handle file(CreateFileW(dllPath.c_str(), GENERIC_READ | GENERIC_EXECUTE,
      FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
   if (!file) { log("MANUALMAP section open-failed err=%lu\n", GetLastError()); return false; }

   HANDLE section = nullptr;
   // An image section wants the map rights, not SECTION_ALL_ACCESS: the wide mask
   // alongside a file handle is what returned 0xc00000f4.
   const unsigned long mapRights = 0x0001 /* QUERY */ | 0x0002 /* MAP_WRITE */
      | 0x0004 /* MAP_READ */ | 0x0008 /* MAP_EXECUTE */;
   // An image section is created read-only by the kernel's own rules; RWX is
   // refused with STATUS_ACCESS_DENIED and a read-only view of an image with
   // executable sections with 0xC000001F.  EXECUTE_READ is the one cap accepted
   // for both, and the writable sections are given their write bit back after
   // the view exists (see the bring-up).
   const LONG created = createSection(&section, mapRights, nullptr, nullptr,
      PAGE_EXECUTE_READ, 0x01000000 /* SEC_IMAGE */, file.get());
   if (created < 0 || section == nullptr) {
      log("MANUALMAP section create-failed status=0x%x\n", static_cast<unsigned>(created));
      return false;
   }

   Handle process(nt::open_process(pid, PROCESS_VM_OPERATION));
   if (!process) { CloseHandle(section); log("MANUALMAP section open-process-failed\n"); return false; }
   void *base = nullptr;
   std::size_t viewSize = 0;
   // ViewShare, not ViewUnmap: an image section's view is shared with the section
   // object, and ViewUnmap with an image is refused (0xC000001F).
   const LONG mapped = mapView(section, process.get(), &base, 0, 0, nullptr, &viewSize,
      1 /* ViewShare */, 0, PAGE_EXECUTE_READ);
   CloseHandle(section);
   if (mapped < 0 || base == nullptr) {
      log("MANUALMAP section map-failed status=0x%x\n", static_cast<unsigned>(mapped));
      return false;
   }
   if (outBase != nullptr) *outBase = reinterpret_cast<std::uintptr_t>(base);
   log("MANUALMAP section base=0x%llx size=0x%llx\n",
      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(base)),
      static_cast<unsigned long long>(viewSize));
   return true;
}
// Bring-up for the image-section route.  Same bridge, same swapchain discovery and
// same argument page as the manual map; the only difference is how the entry is
// found.  A section view is not in the module list and has no name to resolve, so
// the entry is base + the export RVA read out of the file we mapped - the same
// number the kernel laid out, because SEC_IMAGE maps the image's own sections.
bool manual_map_bringup_section(DWORD pid, std::uintptr_t imageBase,
   const std::filesystem::path &dllPath)
{
   g_detectionTriggered = false;
   if (pid == 0 || imageBase == 0) return false;
   std::ifstream file(dllPath, std::ios::binary);
   if (!file) { log("MANUALMAP section bring-up no-file\n"); return false; }
   std::vector<std::uint8_t> image((std::istreambuf_iterator<char>(file)),
      std::istreambuf_iterator<char>());
   if (image.size() < 0x200) { log("MANUALMAP section bring-up short-file\n"); return false; }
   const IMAGE_NT_HEADERS64 *headers = nullptr;
   if (!headers_in_file(image, headers)) {
      log("MANUALMAP section bring-up headers-invalid\n");
      return false;
   }
   {
      std::uint32_t widest = 0;
      std::uint32_t offender = 0;
      if (detection::image_executable_over_floor(image.data(), image.size(), &widest, &offender)) {
         note_detection("bringup", widest, offender);
         return false;
      }
   }
   const auto &nt = *headers;
   // find_export_rva reads an RVA-addressed image; the file on disk is section-
   // offset addressed.  Lay the sections out at their virtual addresses first, or
   // the export directory at its RVA lands on unrelated file bytes and every
   // lookup reads a garbage name count (the first section bring-up's no-export).
   std::vector<std::uint8_t> laidOut(nt.OptionalHeader.SizeOfImage, 0);
   if (laidOut.empty()) { log("MANUALMAP section bring-up no-image-size\n"); return false; }
   std::memcpy(laidOut.data(), image.data(),
      std::min<std::size_t>(nt.OptionalHeader.SizeOfHeaders, image.size()));
   const auto *sections = reinterpret_cast<const IMAGE_SECTION_HEADER *>(
      reinterpret_cast<const std::uint8_t *>(&nt) + sizeof(IMAGE_NT_HEADERS64));
   for (WORD index = 0; index < nt.FileHeader.NumberOfSections; ++index) {
      const auto &sec = sections[index];
      if (sec.SizeOfRawData == 0 || sec.PointerToRawData >= image.size()) continue;
      if (sec.VirtualAddress >= laidOut.size()) continue;
      const std::size_t room = laidOut.size() - sec.VirtualAddress;
      const std::size_t fromFile = std::min<std::size_t>(
         std::min<std::size_t>(sec.SizeOfRawData, room),
         image.size() - sec.PointerToRawData);
      std::memcpy(laidOut.data() + sec.VirtualAddress,
         image.data() + sec.PointerToRawData, fromFile);
   }
   DWORD entryRva = 0;
   if (!find_export_rva(laidOut.data(), laidOut.size(), nt, "DxCacheStartThread", entryRva)) {
      log("MANUALMAP section bring-up no-export\n");
      return false;
   }
   if (entryRva >= nt.OptionalHeader.SizeOfImage || !rva_in_executable_section(nt, entryRva)) {
      log("MANUALMAP section bring-up entry-out-of-image rva=0x%x image=0x%lx\n",
         static_cast<unsigned>(entryRva),
         static_cast<unsigned long>(nt.OptionalHeader.SizeOfImage));
      return false;
   }
   Handle process(nt::open_process(pid, PROCESS_VM_OPERATION | PROCESS_VM_READ
      | PROCESS_VM_WRITE | PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION));
   if (!process) { log("MANUALMAP section bring-up open-failed\n"); return false; }
   // The launcher arms a client the moment it starts, before it has created a
   // swapchain, and the discovery then finds nothing.  Aborting the whole map on
   // that left the client with no bridge page at all (`patchom ... bridge=0`) and
   // depth dead for the session; the record body does not need the chain, it reads
   // the context off the call, so this continues without it instead.
   std::uint64_t swapchain = 0;
   bool haveChain = manual_map_find_swapchain(pid, &swapchain);
   for (int attempt = 0; attempt < 60 && !haveChain; ++attempt) {
      Sleep(500);
      haveChain = manual_map_find_swapchain(pid, &swapchain);
      if (!haveChain && attempt % 10 == 9)
         log("MANUALMAP section bring-up swapchain-wait attempts=%d\n", attempt + 1);
   }
   if (!haveChain)
      log("MANUALMAP section bring-up no-chain (continuing without it)\n");
   auto *bridge = static_cast<std::uint8_t *>(VirtualAllocEx(process.get(), nullptr,
      kBridgeBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
   auto *argPage = static_cast<ManualMapArg *>(VirtualAllocEx(process.get(), nullptr,
      sizeof(ManualMapArg), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
   if (bridge == nullptr || argPage == nullptr) {
      log("MANUALMAP section bring-up alloc-failed\n");
      return false;
   }
   const std::uint64_t bridgeKey = (GetTickCount64()
      ^ (static_cast<std::uint64_t>(pid) << 32)
      ^ reinterpret_cast<std::uint64_t>(bridge)) | 1;
   write_remote(process.get(), bridge + BridgeKeyOffset, &bridgeKey, sizeof(bridgeKey));
   deliver_visual_engine_rva(process.get(), bridge, pid);
   ManualMapArg argument{};
   argument.structSize = sizeof(ManualMapArg);
   argument.bridgeBase = reinterpret_cast<DWORD64>(bridge);
   argument.bridgeSize = kBridgeBytes;
   argument.swapchainObject = swapchain;
   argument.patchSwapchain = haveChain ? 1 : 0;
   argument.sampleOnPresent = 0;   // no sampling: the record body only
   // 25 is the minimal slot-33 record: one live vtable slot, DSV stored, forward.
   // No producer, no Dr1 arm, no copied table.
   argument.bodyStage = 25;
   argument.bringUp = 1;
   // The mapped view keeps the host d3d9 headers, so the stub's own exception
   // directory must come from the file we laid out.  Without this the hook's
   // __try blocks have no unwind entry and a fault ends the client with
   // STATUS_STACK_BUFFER_OVERRUN instead of being handled.
   const auto &exceptionDir =
      nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
   if (exceptionDir.VirtualAddress != 0
       && exceptionDir.Size >= sizeof(RUNTIME_FUNCTION)
       && exceptionDir.Size <= 0x40000
       && exceptionDir.VirtualAddress < nt.OptionalHeader.SizeOfImage
       && exceptionDir.Size <= nt.OptionalHeader.SizeOfImage - exceptionDir.VirtualAddress) {
      argument.imageBase = static_cast<DWORD64>(imageBase);
      argument.excDirRva = exceptionDir.VirtualAddress;
      argument.excDirSize = exceptionDir.Size;
      argument.pdataTable = static_cast<DWORD64>(imageBase) + exceptionDir.VirtualAddress;
      argument.pdataCount = exceptionDir.Size / sizeof(RUNTIME_FUNCTION);
   }
   if (!write_remote(process.get(), argPage, &argument, sizeof(argument))) {
      log("MANUALMAP section bring-up arg-write-failed\n");
      return false;
   }
   // .data and .bss arrive read-only under an EXECUTE_READ view.  Give every
   // writable section its write bit before the entry runs, the same page set the
   // loader would have produced from the image's section table.
   {
      // Sections follow the optional header; IMAGE_FIRST_SECTION wants a
      // non-const NT header and this one is a reference into the file buffer.
      const auto *sec = reinterpret_cast<const IMAGE_SECTION_HEADER *>(
         reinterpret_cast<const std::uint8_t *>(&nt) + sizeof(IMAGE_NT_HEADERS64));
      for (WORD index = 0; index < nt.FileHeader.NumberOfSections; ++index, ++sec) {
         if ((sec->Characteristics & IMAGE_SCN_MEM_WRITE) == 0) continue;
         const DWORD protSize = sec->Misc.VirtualSize != 0
            ? sec->Misc.VirtualSize : sec->SizeOfRawData;
         if (protSize == 0) continue;
         // The section table is file-controlled and this runs on the kernel's
         // own view of the image: a section outside SizeOfImage is forged.
         if (sec->VirtualAddress >= nt.OptionalHeader.SizeOfImage
            || protSize > nt.OptionalHeader.SizeOfImage - sec->VirtualAddress) {
            log("MANUALMAP section bring-up section-out-of-image index=%u va=0x%lx size=0x%lx\n",
               static_cast<unsigned>(index),
               static_cast<unsigned long>(sec->VirtualAddress),
               static_cast<unsigned long>(protSize));
            return false;
         }
         DWORD oldProtect = 0;
         if (!VirtualProtectEx(process.get(),
                reinterpret_cast<void *>(imageBase + sec->VirtualAddress), protSize,
                PAGE_READWRITE, &oldProtect)) {
            log("MANUALMAP section bring-up protect-failed va=0x%lx err=%lu\n",
               static_cast<unsigned long>(sec->VirtualAddress), GetLastError());
         }
      }
   }
   const std::uint64_t entry = static_cast<std::uint64_t>(imageBase) + entryRva;
   Handle thread(CreateRemoteThread(process.get(), nullptr, 0,
      reinterpret_cast<LPTHREAD_START_ROUTINE>(static_cast<std::uintptr_t>(entry)),
      argPage, 0, nullptr));
   if (thread) WaitForSingleObject(thread.get(), 8000);
   log("MANUALMAP section bring-up entry=0x%llx rva=0x%x chain=0x%llx bridge=0x%llx\n",
      static_cast<unsigned long long>(entry), entryRva,
      static_cast<unsigned long long>(swapchain),
      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(bridge)));
   // Bridge base and size stay the first two tokens; patchom reads the third
   // to reuse this discovery instead of walking the address space again.
   if (!write_bridge_handoff(pid, reinterpret_cast<std::uintptr_t>(bridge), kBridgeBytes,
          swapchain))
      log("MANUALMAP section bridge-handoff-write-failed\n");
   return thread ? true : false;
}

namespace {
// Lay a file image out at its RVAs: the shape a section view would have.
std::vector<std::uint8_t> lay_out_image(const std::vector<std::uint8_t> &image,
   const IMAGE_NT_HEADERS64 &nt)
{
   std::vector<std::uint8_t> out(nt.OptionalHeader.SizeOfImage, 0);
   if (out.empty() || image.empty()) return out;
   std::memcpy(out.data(), image.data(),
      std::min<std::size_t>(nt.OptionalHeader.SizeOfHeaders, image.size()));
   const auto *sections = reinterpret_cast<const IMAGE_SECTION_HEADER *>(
      reinterpret_cast<const std::uint8_t *>(&nt) + sizeof(IMAGE_NT_HEADERS64));
   for (WORD index = 0; index < nt.FileHeader.NumberOfSections; ++index) {
      const auto &sec = sections[index];
      if (sec.SizeOfRawData == 0 || sec.PointerToRawData >= image.size()) continue;
      if (sec.VirtualAddress >= out.size()) continue;
      const std::size_t room = out.size() - sec.VirtualAddress;
      const std::size_t fromFile = std::min<std::size_t>(
         std::min<std::size_t>(sec.SizeOfRawData, room),
         image.size() - sec.PointerToRawData);
      std::memcpy(out.data() + sec.VirtualAddress,
         image.data() + sec.PointerToRawData, fromFile);
   }
   return out;
}

// The image is not at its preferred base inside a section view, so every DIR64
// entry has to move by the delta before the bytes are written.
void apply_relocations(std::vector<std::uint8_t> &image, const IMAGE_NT_HEADERS64 &nt,
   std::int64_t delta)
{
   if (delta == 0) return;
   const auto &dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
   if (dir.VirtualAddress == 0 || dir.VirtualAddress >= image.size()) return;
   std::size_t offset = dir.VirtualAddress;
   const std::size_t end = std::min<std::size_t>(image.size(),
      dir.VirtualAddress + dir.Size);
   while (offset + sizeof(IMAGE_BASE_RELOCATION) <= end) {
      const auto *block = reinterpret_cast<const IMAGE_BASE_RELOCATION *>(
         image.data() + offset);
      if (block->SizeOfBlock < sizeof(IMAGE_BASE_RELOCATION)) break;
      const std::size_t count =
         (block->SizeOfBlock - sizeof(IMAGE_BASE_RELOCATION)) / sizeof(WORD);
      const WORD *entries = reinterpret_cast<const WORD *>(block + 1);
      for (std::size_t i = 0; i < count; ++i) {
         const WORD type = static_cast<WORD>(entries[i] >> 12);
         const WORD where = static_cast<WORD>(entries[i] & 0x0FFF);
         const std::size_t at = block->VirtualAddress + where;
         if (type == IMAGE_REL_BASED_DIR64 && at + sizeof(std::uint64_t) <= image.size()) {
            std::uint64_t value = 0;
            std::memcpy(&value, image.data() + at, sizeof(value));
            value += static_cast<std::uint64_t>(delta);
            std::memcpy(image.data() + at, &value, sizeof(value));
         } else if (type == IMAGE_REL_BASED_HIGHLOW
                    && at + sizeof(std::uint32_t) <= image.size()) {
            std::uint32_t value = 0;
            std::memcpy(&value, image.data() + at, sizeof(value));
            value += static_cast<std::uint32_t>(delta);
            std::memcpy(image.data() + at, &value, sizeof(value));
         }
      }
      offset += block->SizeOfBlock;
   }
}

// System DLLs sit at the same address in every process of the same boot, so a
// local GetProcAddress is the address the client will use.  The overlay has no
// loader to do this for it.
bool resolve_imports(std::vector<std::uint8_t> &image, const IMAGE_NT_HEADERS64 &nt)
{
   const auto &dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
   if (dir.VirtualAddress == 0) return true;
   if (dir.VirtualAddress >= image.size()
      || sizeof(IMAGE_IMPORT_DESCRIPTOR) > image.size() - dir.VirtualAddress)
      return false;
   auto *descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(
      image.data() + dir.VirtualAddress);
   // Bounded by the image, not by a terminator inside it: a descriptor table
   // with no null entry, or one that points back at itself, runs out of room.
   for (;; ++descriptor) {
      const auto descAt = static_cast<std::size_t>(
         reinterpret_cast<const std::uint8_t *>(descriptor) - image.data());
      if (descAt > image.size() || sizeof(*descriptor) > image.size() - descAt)
         return false;
      if (descriptor->Name == 0) break;
      if (descriptor->Name >= image.size()) return false;
      const char *library = reinterpret_cast<const char *>(
         image.data() + descriptor->Name);
      if (std::memchr(library, '\0', image.size() - descriptor->Name) == nullptr)
         return false;
      HMODULE module = LoadLibraryA(library);
      if (module == nullptr) return false;
      if (descriptor->FirstThunk == 0 || descriptor->FirstThunk >= image.size()) continue;
      auto *iat = reinterpret_cast<std::uint64_t *>(image.data() + descriptor->FirstThunk);
      const std::uint64_t *names = descriptor->OriginalFirstThunk != 0
         && descriptor->OriginalFirstThunk < image.size()
         ? reinterpret_cast<const std::uint64_t *>(
              image.data() + descriptor->OriginalFirstThunk)
         : nullptr;
      for (std::size_t i = 0; names != nullptr; ++i) {
         const auto namesAt = static_cast<std::size_t>(
            reinterpret_cast<const std::uint8_t *>(names + i) - image.data());
         const auto iatAt = static_cast<std::size_t>(
            reinterpret_cast<const std::uint8_t *>(iat + i) - image.data());
         if (namesAt > image.size() || sizeof(std::uint64_t) > image.size() - namesAt
            || iatAt > image.size() || sizeof(std::uint64_t) > image.size() - iatAt)
            return false;
         const std::uint64_t entry = names[i];
         if (entry == 0) break;
         FARPROC function = nullptr;
         if ((entry & 0x8000000000000000ULL) != 0) {
            function = GetProcAddress(module, reinterpret_cast<LPCSTR>(entry & 0xFFFF));
         } else if (entry < image.size() - 2) {
            const char *name = reinterpret_cast<LPCSTR>(image.data() + entry + 2);
            if (std::memchr(name, '\0', image.size() - entry - 2) == nullptr) return false;
            function = GetProcAddress(module, name);
         }
         if (function == nullptr) return false;
         iat[i] = reinterpret_cast<std::uint64_t>(function);
      }
   }
   return true;
}
} // namespace

// MV's delivery, copied: the image section is created from a system DLL, so the
// VAD and GetMappedFileName report System32 and not this project's folder - the
// string the client's "incompatible software" dialog prints.  Our own image is
// then written over those pages, which makes them private copies inside that
// view; the host's header page is left untouched.  Measured on a live MV client:
// its payload sits at a d3d9.dll-backed view whose header still matches the real
// d3d9 bytes while its code pages do not.
bool manual_map_disguised(DWORD pid, const std::filesystem::path &stubPath,
   const std::filesystem::path &hostPath, std::uintptr_t *outBase)
{
   g_detectionTriggered = false;
   if (pid == 0 || outBase == nullptr) return false;
   const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
   auto createSection = reinterpret_cast<NtCreateSectionFn>(
      GetProcAddress(ntdll, "NtCreateSection"));
   auto mapView = reinterpret_cast<NtMapViewOfSectionFn>(
      GetProcAddress(ntdll, "NtMapViewOfSection"));
   if (createSection == nullptr || mapView == nullptr) return false;

   Handle host(CreateFileW(hostPath.c_str(), GENERIC_READ | GENERIC_EXECUTE,
      FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
   if (!host) { log("DISGUISE host-open-failed err=%lu\n", GetLastError()); return false; }
   HANDLE section = nullptr;
   const unsigned long rights = 0x1 /* QUERY */ | 0x2 /* MAP_WRITE */
      | 0x4 /* MAP_READ */ | 0x8 /* MAP_EXECUTE */;
   LONG status = createSection(&section, rights, nullptr, nullptr,
      PAGE_EXECUTE_READ, 0x01000000 /* SEC_IMAGE */, host.get());
   if (status < 0 || section == nullptr) {
      log("DISGUISE section-failed status=0x%x\n", static_cast<unsigned>(status));
      return false;
   }
   Handle process(nt::open_process(pid, PROCESS_VM_OPERATION | PROCESS_VM_READ
      | PROCESS_VM_WRITE | PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION));
   if (!process) { CloseHandle(section); log("DISGUISE open-failed\n"); return false; }
   void *base = nullptr;
   std::size_t viewSize = 0;
   status = mapView(section, process.get(), &base, 0, 0, nullptr, &viewSize, 1, 0,
      PAGE_EXECUTE_READ);
   CloseHandle(section);
   if (status < 0 || base == nullptr) {
      log("DISGUISE map-failed status=0x%x\n", static_cast<unsigned>(status));
      return false;
   }
   // Any refusal below must hand the borrowed view back: a failed map that
   // leaves the host image mapped in the client leaks the view for the session.
   struct MappedView {
      HANDLE process = nullptr;
      void *base = nullptr;
      bool keep = false;
      MappedView(HANDLE processValue, void *baseValue) : process(processValue), base(baseValue) {}
      ~MappedView()
      {
         if (!keep && process != nullptr && base != nullptr) nt::NtUnmapViewOfSection(process, base);
      }
   } mappedView(process.get(), base);

   std::ifstream stub(stubPath, std::ios::binary);
   if (!stub) { log("DISGUISE stub-open-failed\n"); return false; }
   std::vector<std::uint8_t> image((std::istreambuf_iterator<char>(stub)),
      std::istreambuf_iterator<char>());
   if (image.size() < 0x200) return false;
   const IMAGE_NT_HEADERS64 *headers = nullptr;
   if (!headers_in_file(image, headers)) { log("DISGUISE headers-invalid\n"); return false; }
   {
      std::uint32_t widest = 0;
      std::uint32_t offender = 0;
      if (detection::image_executable_over_floor(image.data(), image.size(), &widest, &offender)) {
         note_detection("disguised", widest, offender);
         return false;
      }
   }
   const auto &nt = *headers;
   // The view belongs to the host module and is sized by its image: ours has to
   // fit inside it, or every write below runs into unrelated client memory.
   if (nt.OptionalHeader.SizeOfImage > viewSize) {
      log("DISGUISE image-does-not-fit view=0x%llx image=0x%lx\n",
         static_cast<unsigned long long>(viewSize),
         static_cast<unsigned long>(nt.OptionalHeader.SizeOfImage));
      return false;
   }
   auto laidOut = lay_out_image(image, nt);
   if (laidOut.empty()) return false;
   const std::uint64_t mapped = reinterpret_cast<std::uintptr_t>(base);
   apply_relocations(laidOut, nt, static_cast<std::int64_t>(
      mapped - nt.OptionalHeader.ImageBase));
   if (!resolve_imports(laidOut, nt)) {
      log("DISGUISE imports-failed\n");
      return false;
   }

   // Header page stays the host's: that is the part the client can read back and
   // compare, and the part that makes the view look like a system image.
   const std::size_t start = std::min<std::size_t>(
      nt.OptionalHeader.SizeOfHeaders, laidOut.size());
   if (start > viewSize || laidOut.size() - start > viewSize - start) {
      log("DISGUISE image-does-not-fit view=0x%llx image=0x%llx\n",
         static_cast<unsigned long long>(viewSize),
         static_cast<unsigned long long>(laidOut.size()));
      return false;
   }
   DWORD old = 0;
   if (start < laidOut.size()) {
      if (!VirtualProtectEx(process.get(),
             static_cast<std::uint8_t *>(base) + start, laidOut.size() - start,
             PAGE_EXECUTE_READWRITE, &old)) {
         log("DISGUISE protect-failed err=%lu\n", GetLastError());
         return false;
      }
      if (!write_remote(process.get(), static_cast<std::uint8_t *>(base) + start,
             laidOut.data() + start, laidOut.size() - start)) {
         log("DISGUISE write-failed err=%lu\n", GetLastError());
         return false;
      }
   }
   const auto *sections = reinterpret_cast<const IMAGE_SECTION_HEADER *>(
      reinterpret_cast<const std::uint8_t *>(&nt) + sizeof(IMAGE_NT_HEADERS64));
   for (WORD index = 0; index < nt.FileHeader.NumberOfSections; ++index) {
      const auto &sec = sections[index];
      const DWORD size = sec.Misc.VirtualSize != 0
         ? sec.Misc.VirtualSize : sec.SizeOfRawData;
      if (size == 0) continue;
      if (sec.VirtualAddress >= nt.OptionalHeader.SizeOfImage
         || size > nt.OptionalHeader.SizeOfImage - sec.VirtualAddress
         || sec.VirtualAddress >= viewSize || size > viewSize - sec.VirtualAddress) {
         log("DISGUISE section-out-of-view index=%u va=0x%lx size=0x%lx view=0x%llx\n",
            static_cast<unsigned>(index), static_cast<unsigned long>(sec.VirtualAddress),
            static_cast<unsigned long>(size),
            static_cast<unsigned long long>(viewSize));
         return false;
      }
      const DWORD protection = (sec.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0
         ? PAGE_EXECUTE_READ
         : ((sec.Characteristics & IMAGE_SCN_MEM_WRITE) != 0 ? PAGE_READWRITE
                                                            : PAGE_READONLY);
      DWORD previous = 0;
      if (!VirtualProtectEx(process.get(),
             static_cast<std::uint8_t *>(base) + sec.VirtualAddress, size,
             protection, &previous))
         log("DISGUISE section-protect-failed index=%u err=%lu\n",
            static_cast<unsigned>(index), GetLastError());
   }
   // The header page kept the RWX the bulk write left behind; put it back to the
   // read-only the host image had, so the view does not advertise itself.
   {
      DWORD headerOld = 0;
      const std::size_t headerBytes = std::min<std::size_t>(
         nt.OptionalHeader.SizeOfHeaders, 0x1000);
      if (headerBytes > viewSize
         || !VirtualProtectEx(process.get(), base, headerBytes, PAGE_READONLY, &headerOld))
         log("DISGUISE header-protect-failed err=%lu\n", GetLastError());
   }
   *outBase = reinterpret_cast<std::uintptr_t>(base);
   mappedView.keep = true;
   log("DISGUISE base=0x%llx host=%ls image=0x%x\n",
      static_cast<unsigned long long>(mapped), hostPath.c_str(),
      static_cast<unsigned>(nt.OptionalHeader.SizeOfImage));
   return true;
}

// Host-side slot install, no thread.  A local device gives d3d11's vtable for this
// exact module build; the module offset translates it into the client.  The
// original pointer and the bridge go into the image's exported seed struct first,
// because on this route the body never ran its own install.
// The exact Present address this machine's dxgi exports, measured in this
// process once: build a throwaway chain and read slot 8 of its table.  The RVA
// is the same file the client maps, so base + rva is the client's Present.
//
// The measurement is only valid when Present is inside the dxgi just loaded.  A
// PrismShade proxy sitting beside the injector can own the probe chain's vtable
// instead, and its offset means nothing in the client's dxgi: the scan below
// would then match nothing.  Refuse the probe rather than write a hook at an
// address that happens to hold some other code.
static DWORD64 probe_local_present_rva()
{
   // One measurement per process: the module cannot change under it, and a
   // repeated re-arm must not stand up another device and window for nothing.
   static DWORD64 measured = 0;
   if (measured != 0) return measured;
   wchar_t folder[MAX_PATH]{};
   if (GetSystemDirectoryW(folder, MAX_PATH) == 0) return 0;
   const std::wstring path = std::wstring(folder) + L"\\dxgi.dll";
   HMODULE dxgi = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
   if (dxgi == nullptr) return 0;
   HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
   if (d3d11 == nullptr) return 0;
   using Create_t = HRESULT(WINAPI *)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
      const D3D_FEATURE_LEVEL *, UINT, UINT, const DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **,
      ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
   const auto create = reinterpret_cast<Create_t>(
      GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain"));
   if (create == nullptr) return 0;
   WNDCLASSW windowClass{};
   windowClass.lpfnWndProc = DefWindowProcW;
   windowClass.hInstance = GetModuleHandleW(nullptr);
   windowClass.lpszClassName = L"PrismShadePresentProbe";
   RegisterClassW(&windowClass);
   HWND window = CreateWindowW(windowClass.lpszClassName, L"", WS_OVERLAPPED, 0, 0, 32, 32,
      nullptr, nullptr, windowClass.hInstance, nullptr);
   if (window == nullptr) return 0;
   DXGI_SWAP_CHAIN_DESC description{};
   description.BufferCount = 1;
   description.BufferDesc.Width = 32;
   description.BufferDesc.Height = 32;
   description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
   description.OutputWindow = window;
   description.SampleDesc.Count = 1;
   description.Windowed = TRUE;
   IDXGISwapChain *swap = nullptr;
   ID3D11Device *device = nullptr;
   ID3D11DeviceContext *context = nullptr;
   D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
   HRESULT created = create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
      D3D11_SDK_VERSION, &description, &swap, &device, &level, &context);
   if (FAILED(created)) {
      created = create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
         D3D11_SDK_VERSION, &description, &swap, &device, &level, &context);
   }
   DWORD64 rva = 0;
   if (SUCCEEDED(created) && swap != nullptr) {
      void **table = *reinterpret_cast<void ***>(swap);
      void *present = table[8];
      // The chain must report a Present that belongs to the dxgi forced in
      // above.  Any other owner means d3d11 bound to a different dxgi.dll (the
      // proxy beside the injector) and the offset would be read against the
      // wrong file in the client.
      if (present != nullptr && owning_module(present) == dxgi) {
         std::uint8_t headers[0x400]{};
         SIZE_T loaded = 0;
         if (ReadProcessMemory(GetCurrentProcess(), dxgi, headers, sizeof(headers), &loaded)
             && loaded == sizeof(headers)) {
            const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(headers);
            if (dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0
                && static_cast<std::size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64)
                   <= sizeof(headers)) {
               const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(
                  headers + dos->e_lfanew);
               const std::uint64_t offset = reinterpret_cast<std::uintptr_t>(present)
                  - reinterpret_cast<std::uintptr_t>(dxgi);
               if (nt->Signature == IMAGE_NT_SIGNATURE
                   && offset < nt->OptionalHeader.SizeOfImage) rva = offset;
            }
         }
      }
      if (rva == 0) {
         // The kit's dxgi is already loaded in this process (it sits beside the
         // injector), so d3d11 binds to it and the probe cannot see System32's
         // Present.  Measure it in a copy of this exe placed where no dxgi lies
         // beside it, and read the RVA back from a file.
         wchar_t child[4]{};
         if (GetEnvironmentVariableW(L"PRISMSHADE_PRESENT_PROBE_CHILD", child, 4) == 0) {
            wchar_t exe[MAX_PATH]{};
            wchar_t temp[MAX_PATH]{};
            if (GetModuleFileNameW(nullptr, exe, MAX_PATH) != 0
                && GetTempPathW(MAX_PATH, temp) != 0) {
               const std::wstring copy = std::wstring(temp) + L"ps-present-probe.exe";
               const std::wstring result = std::wstring(temp) + L"ps-present-rva.txt";
               // This copy is executed, so it must not sit in %TEMP% where any
               // process of this user can rewrite it between the copy and the
               // create: stage it as a private file first.
               {
                  Handle staged = create_private_file(copy);
                  if (staged) {
                     staged.reset();
                     CopyFileW(exe, copy.c_str(), FALSE);
                  }
               }
               DeleteFileW(result.c_str());
               SetEnvironmentVariableW(L"PRISMSHADE_PRESENT_PROBE_CHILD", L"1");
               STARTUPINFOW startup{};
               startup.cb = sizeof(startup);
               PROCESS_INFORMATION process{};
               std::wstring command = L"\"" + copy + L"\" present-probe";
               if (CreateProcessW(copy.c_str(), command.data(), nullptr, nullptr, FALSE,
                      CREATE_NO_WINDOW, nullptr, temp, &startup, &process)) {
                  WaitForSingleObject(process.hProcess, 10000);
                  CloseHandle(process.hThread);
                  CloseHandle(process.hProcess);
               }
               SetEnvironmentVariableW(L"PRISMSHADE_PRESENT_PROBE_CHILD", nullptr);
               HANDLE file = CreateFileW(result.c_str(), GENERIC_READ, FILE_SHARE_READ,
                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
               if (file != INVALID_HANDLE_VALUE) {
                  char text[64]{};
                  DWORD got = 0;
                  ReadFile(file, text, sizeof(text) - 1, &got, nullptr);
                  CloseHandle(file);
                  if (got != 0) rva = _strtoui64(text, nullptr, 16);
               }
               DeleteFileW(result.c_str());
               DeleteFileW(copy.c_str());
            }
         }
      }
      if (rva == 0) log("PATCHOM present probe-foreign-module\n");
   }
   if (swap != nullptr) swap->Release();
   if (context != nullptr) context->Release();
   if (device != nullptr) device->Release();
   DestroyWindow(window);
   measured = rva;
   return rva;
}

// The client's dxgi holds the swapchain's method table in its read-only data.
// Present's address is measured here, once, from this machine's own dxgi and
// rebased onto the client module - the client maps the same file, so the RVA
// holds.  A table is accepted only when slot 8 is that exact address and slots
// 0..7 all land in an executable section.  The previous attempt matched any
// Present-shaped prologue, patched a guessed table, and never saw a Present.
DWORD64 manual_map_probe_present_rva()
{
   return probe_local_present_rva();
}

static std::size_t find_present_tables(HANDLE process, DWORD pid,
   std::vector<std::uint64_t> &slotAddresses, std::uint64_t *originalOut,
   std::uint64_t exactMatch = 0)
{
   slotAddresses.clear();
   if (originalOut != nullptr) *originalOut = 0;
   if (process == nullptr || pid == 0) return 0;
   const std::uintptr_t base = remote_module_base(pid, L"dxgi.dll");
   if (base == 0) {
      log("PATCHOM present rva=0 tables=0 no-client-dxgi\n");
      return 0;
   }
   // The probe can be blinded by the kit's PrismShade dxgi loaded beside the
   // injector.  The scan itself is exact, so trying the RVAs measured on this
   // machine's dxgi builds is safe: a wrong value matches no table and writes
   // nothing.
   std::vector<DWORD64> probeCandidates;
   const DWORD64 measuredPresent = exactMatch != 0 ? 0 : probe_local_present_rva();
   if (measuredPresent != 0) {
      probeCandidates.push_back(measuredPresent);
   } else if (exactMatch == 0) {
      probeCandidates.push_back(0x84c0);
      probeCandidates.push_back(0x2a20);
   }
   DWORD64 matchedPresent = 0;
   const DWORD64 span = remote_image_size(process, base, 0);
   if (span < 0x1000 || span > 0x4000000) {
      log("PATCHOM present rva=0x%llx image-size=%llu\n",
         static_cast<unsigned long long>(measuredPresent),
         static_cast<unsigned long long>(span));
      return 0;
   }
   std::vector<std::uint8_t> image(static_cast<std::size_t>(span));
   SIZE_T got = 0;
   if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base), image.data(),
          image.size(), &got) || got != image.size()) {
      // Never silent: a module that cannot be read is a fact the log has to
      // carry, or a session with no colour looks like a client that ignored us.
      log("PATCHOM present read-failed error=%lu got=%llu want=%llu\n", GetLastError(),
         static_cast<unsigned long long>(got),
         static_cast<unsigned long long>(image.size()));
      return 0;
   }
   const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(image.data());
   if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0
       || static_cast<std::size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64)
          > image.size()) return 0;
   const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(image.data() + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
   const auto *section = IMAGE_FIRST_SECTION(nt);
   struct Range { std::uint64_t begin, end; };
   Range code[16]{};
   Range readOnly[16]{};
   unsigned codeCount = 0;
   unsigned readOnlyCount = 0;
   for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
      if (i >= 16) break;
      const std::uint64_t begin = base + section[i].VirtualAddress;
      const std::uint64_t size = section[i].Misc.VirtualSize != 0
         ? section[i].Misc.VirtualSize : section[i].SizeOfRawData;
      if (size == 0) continue;
      if ((section[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0 && codeCount < 16) {
         code[codeCount++] = {begin, begin + size};
      } else if ((section[i].Characteristics & IMAGE_SCN_MEM_READ) != 0
          && (section[i].Characteristics & IMAGE_SCN_MEM_WRITE) == 0
          && readOnlyCount < 16) {
         readOnly[readOnlyCount++] = {begin, begin + size};
      }
   }
   const auto inside = [](const Range *ranges, unsigned count, std::uint64_t value) {
      for (unsigned i = 0; i < count; ++i) {
         if (value >= ranges[i].begin && value < ranges[i].end) return true;
      }
      return false;
   };
   constexpr std::size_t kMaxTables = 8;
   for (unsigned s = 0; s < readOnlyCount && slotAddresses.size() < kMaxTables; ++s) {
      const std::uint64_t offset = readOnly[s].begin - base;
      if (offset >= image.size()) continue;
      const std::uint64_t bytes = std::min<std::uint64_t>(
         readOnly[s].end - readOnly[s].begin, image.size() - offset);
      for (std::uint64_t at = 0;
           at + 0x48 <= bytes && slotAddresses.size() < kMaxTables; at += 8) {
         const auto *slot = reinterpret_cast<const std::uint64_t *>(image.data() + offset + at);
         // Slot 8 is Present of this dxgi build - or our own body from an
         // earlier arm.  A restart leaves the module table pointing at the
         // previous stub image; matching only the untouched Present made that
         // restart find no table at all, which is why colour came back on the
         // composite path after every relaunch.
         bool presentMatch = false;
         if (exactMatch != 0) {
            presentMatch = slot[8] == exactMatch;
         } else {
            for (DWORD64 candidate : probeCandidates) {
               if (slot[8] == base + candidate) {
                  matchedPresent = candidate;
                  presentMatch = true;
                  break;
               }
            }
         }
         bool previouslyHooked = false;
         if (!presentMatch && exactMatch == 0 && slot[8] != 0
             && (slot[8] < base || slot[8] >= base + span)) {
            previouslyHooked = !probeCandidates.empty();
            if (previouslyHooked) matchedPresent = probeCandidates.front();
         }
         if (!presentMatch && !previouslyHooked) continue;
         bool table = true;
         for (unsigned k = 0; k < 8 && table; ++k)
            table = inside(code, codeCount, slot[k]);
         if (!table) continue;
         slotAddresses.push_back(base + offset + at + 0x40);
      }
   }
   log("PATCHOM present rva=0x%llx tables=%zu\n",
      static_cast<unsigned long long>(matchedPresent), slotAddresses.size());
   if (!slotAddresses.empty() && originalOut != nullptr) *originalOut = base + matchedPresent;
   return slotAddresses.size();
}

// One 8-byte slot per table, written as data.  Protection is restored whatever
// the write returned, so a failed write cannot leave a table writable.
static std::size_t apply_present_tables(HANDLE process,
   const std::vector<std::uint64_t> &slotAddresses, std::uint64_t hookAddress)
{
   std::size_t applied = 0;
   if (process == nullptr || hookAddress == 0) return 0;
   for (std::uint64_t slot : slotAddresses) {
      DWORD previous = 0;
      if (!VirtualProtectEx(process, reinterpret_cast<void *>(slot),
             sizeof(hookAddress), PAGE_READWRITE, &previous)) {
         log("PATCHOM present protect-failed slot=0x%llx error=%lu\n",
            static_cast<unsigned long long>(slot), GetLastError());
         continue;
      }
      const bool wrote = write_remote(process, reinterpret_cast<void *>(slot),
         &hookAddress, sizeof(hookAddress));
      DWORD restored = 0;
      if (!VirtualProtectEx(process, reinterpret_cast<void *>(slot),
             sizeof(hookAddress), previous, &restored)) {
         log("PATCHOM present restore-failed slot=0x%llx error=%lu\n",
            static_cast<unsigned long long>(slot), GetLastError());
      }
      if (wrote) ++applied;
   }
   log("PATCHOM present applied=%zu hook=0x%llx\n", applied,
      static_cast<unsigned long long>(hookAddress));
   return applied;
}

// Bring-up records the swapchain it found as the third token of the bridge
// handoff file.  patchom is a separate process and used to redo the whole
// address-space scan; read the recorded object, then validate it before use.
static bool read_handoff_swapchain(DWORD pid, std::uint64_t *swapchain)
{
   if (swapchain == nullptr) return false;
   *swapchain = 0;
   std::uint64_t chain = 0;
   if (!read_bridge_handoff(pid, nullptr, nullptr, &chain) || chain == 0) return false;
   *swapchain = chain;
   return true;
}

static bool validate_handoff_swapchain(HANDLE process, DWORD pid, std::uint64_t swapchain,
   std::uintptr_t stubBase = 0, std::size_t stubSize = 0)
{
   if (process == nullptr || swapchain < 0x10000 || swapchain >= (1ULL << 47)) return false;
   std::uint64_t vtable = 0;
   SIZE_T got = 0;
   if (!ReadProcessMemory(process,
          reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(swapchain)), &vtable,
          sizeof(vtable), &got) || got != sizeof(vtable)
       || vtable < 0x10000 || vtable >= (1ULL << 47)) return false;
   std::uint64_t present = 0;
   if (!ReadProcessMemory(process,
          reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(vtable + 8 * 8)), &present,
          sizeof(present), &got) || got != sizeof(present)) return false;
   // The stub may already have swapped in its copied swapchain table at
   // bring-up; that table's Present is hook_present_colour inside our image.
   if (stubBase != 0 && stubSize != 0
       && present >= static_cast<std::uint64_t>(stubBase)
       && present < static_cast<std::uint64_t>(stubBase) + stubSize) {
      return true;
   }
   const std::uintptr_t dxgiBase = remote_module_base(pid, L"dxgi.dll");
   if (dxgiBase == 0) return false;
   const DWORD64 span = remote_image_size(process, dxgiBase, 0x200000);
   if (span == 0 || present < static_cast<std::uint64_t>(dxgiBase)
       || present >= static_cast<std::uint64_t>(dxgiBase) + span) return false;
   return true;
}

bool manual_map_patch_om(DWORD pid, std::uintptr_t imageBase,
   const std::filesystem::path &stubPath, std::size_t slotIndex, bool restore)
{
   g_detectionTriggered = false;
   if (pid == 0 || imageBase == 0) return false;
   log("PATCHOM begin pid=%lu base=0x%llx slot=%zu\n", pid,
      static_cast<unsigned long long>(imageBase), slotIndex);
   // The table is anchored on slot 53 and every write is anchor + slot * 8: an
   // index past the cloned table writes into adjacent heap.
   if (slotIndex >= 64) {
      log("PATCHOM slot-out-of-range slot=%zu\n", slotIndex);
      return false;
   }
   std::ifstream file(stubPath, std::ios::binary);
   if (!file) { log("PATCHOM no-stub\n"); return false; }
   std::vector<std::uint8_t> image((std::istreambuf_iterator<char>(file)),
      std::istreambuf_iterator<char>());
   if (image.size() < 0x200) return false;
   const IMAGE_NT_HEADERS64 *headers = nullptr;
   if (!headers_in_file(image, headers)) { log("PATCHOM headers-invalid\n"); return false; }
   if (!restore) {
      std::uint32_t widest = 0;
      std::uint32_t offender = 0;
      if (detection::image_executable_over_floor(image.data(), image.size(), &widest, &offender)) {
         note_detection("patchom", widest, offender);
         return false;
      }
   }
   const auto &nt = *headers;
   auto laidOut = lay_out_image(image, nt);
   DWORD hookSetRva = 0;
   DWORD hookUavRva = 0;
   DWORD seedRva = 0;
   // OMSetRenderTargets (slot 33) and OMSetRenderTargetsAndUnorderedAccessViews
   // (slot 34) have different arities; each slot gets the matching export so the
   // forward call never reads past OMSetRenderTargets' four real arguments.
   if (!find_export_rva(laidOut.data(), laidOut.size(), nt, "DxCacheOmRecordSet", hookSetRva)
       || !find_export_rva(laidOut.data(), laidOut.size(), nt, "DxCacheOmRecord", hookUavRva)
       || !find_export_rva(laidOut.data(), laidOut.size(), nt, "gHostSeed", seedRva)) {
      log("PATCHOM exports-missing set=%u uav=%u seed=%u\n", hookSetRva, hookUavRva, seedRva);
      return false;
   }
   DWORD hookRva = slotIndex == 33 ? hookSetRva : hookUavRva;
   // Both addresses are written into the client: the hook has to be executable
   // code of this image and the seed writable data of it.
   if (hookRva >= nt.OptionalHeader.SizeOfImage || !rva_in_executable_section(nt, hookRva)
      || seedRva >= nt.OptionalHeader.SizeOfImage) {
      log("PATCHOM export-out-of-image hook=%u seed=%u image=0x%lx\n", hookRva, seedRva,
         static_cast<unsigned long>(nt.OptionalHeader.SizeOfImage));
      return false;
   }

   log("PATCHOM stub exports hook=%u set=%u uav=%u seed=%u\n", hookRva, hookSetRva,
      hookUavRva, seedRva);
   // The launcher arms the depth host the moment the client process appears,
   // usually before it has created a device.  A client with no d3d11 loaded has
   // no slot 33 to patch, so wait for the module instead of failing the session:
   // a tester's machine reported client d3d11=0 twice and lost depth for the run.
   std::uint64_t clientD3d11 = remote_module_base(pid, L"d3d11.dll");
   if (clientD3d11 == 0) {
      log("PATCHOM waiting for client d3d11\n");
      for (int attempt = 0; clientD3d11 == 0 && attempt < 120; ++attempt) {
         Sleep(250);
         clientD3d11 = remote_module_base(pid, L"d3d11.dll");
      }
   }
   HMODULE localD3d11 = LoadLibraryW(L"d3d11.dll");
   if (localD3d11 == nullptr) { log("PATCHOM no-d3d11\n"); return false; }
   log("PATCHOM local d3d11=0x%llx\n",
      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(localD3d11)));
   using CreateDevice_t = HRESULT (WINAPI *)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE,
      UINT, const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **,
      D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
   const auto createDevice = reinterpret_cast<CreateDevice_t>(
      GetProcAddress(localD3d11, "D3D11CreateDevice"));
   ID3D11Device *device = nullptr;
   ID3D11DeviceContext *context = nullptr;
   D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
   if (createDevice == nullptr
       || FAILED(createDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
             D3D11_SDK_VERSION, &device, &level, &context))
       || context == nullptr) {
      log("PATCHOM no-local-device\n");
      return false;
   }
   log("PATCHOM local device ok context=0x%llx\n",
      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(context)));
   void **table = *reinterpret_cast<void ***>(context);
   const std::uint64_t localBase = reinterpret_cast<std::uint64_t>(localD3d11);
   log("PATCHOM table=0x%llx client d3d11=0x%llx\n",
      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(table)),
      static_cast<unsigned long long>(clientD3d11));
   if (table == nullptr || clientD3d11 == 0) {
      context->Release();
      device->Release();
      log("PATCHOM no-vtable client=0x%llx\n",
         static_cast<unsigned long long>(clientD3d11));
      return false;
   }
   // Translate the slot's own entry, not the table pointer: the local vtable can
   // sit outside the module range this arithmetic assumes, and the first attempt
   // produced an address below the module base (a wrapped, unreadable one).  The
   // entry is what the host already translates successfully when it seeds the
   // relay, so use it and then find the live slot that holds it.
   // Read every slot before the context is released.  The table is not d3d11's
   // .rdata on this build: the context carries a heap copy of it, and Release
   // frees that page (or unmaps it).  Reading table[33] after Release was a
   // use-after-free - the fault was at RVA 0x1bf0e, `mov r12,[rbx+108h]`, and
   // it's why patchom randomly exited 0xC0000005.
   const std::uint64_t localSlot = reinterpret_cast<std::uint64_t>(table[slotIndex]);
   const std::uint64_t localOm32 = reinterpret_cast<std::uint64_t>(table[32]);
   const std::uint64_t localClear = reinterpret_cast<std::uint64_t>(table[53]);
   const std::uint64_t localOm33 = reinterpret_cast<std::uint64_t>(table[33]);
   // RSSetViewports (vtable slot 44, D3D11 SDK order): the scene viewport is
   // recorded from its arguments so dynamic-resolution depth is not left in a
   // corner of a full-size target.
   const std::uint64_t localRs44 = reinterpret_cast<std::uint64_t>(table[44]);
   // PSSetShader (slot 9): the UI boundary signal for under-UI grading.
   const std::uint64_t localPs9 = reinterpret_cast<std::uint64_t>(table[9]);
   context->Release();
   device->Release();
   if (localSlot <= localBase || clientD3d11 == 0) {
      log("PATCHOM slot-translate-failed local=0x%llx base=0x%llx client=0x%llx\n",
         static_cast<unsigned long long>(localSlot),
         static_cast<unsigned long long>(localBase),
         static_cast<unsigned long long>(clientD3d11));
      return false;
   }
   // Locate the table by slot 33 whatever slot is being patched: the hit is then
   // always at table+0x108, and the requested slot is an offset from that base.
   const std::uint64_t clientOm = clientD3d11 + (localOm33 - localBase);
   const std::uint64_t clientOm32 = clientD3d11 + (localOm32 - localBase);
   const std::uint64_t clientClear = clientD3d11 + (localClear - localBase);
   const std::uint64_t moduleRs = localRs44 > localBase
      ? clientD3d11 + (localRs44 - localBase) : 0;
   const std::uint64_t modulePs = localPs9 > localBase
      ? clientD3d11 + (localPs9 - localBase) : 0;

   Handle process(nt::open_process(pid, PROCESS_VM_OPERATION | PROCESS_VM_READ
      | PROCESS_VM_WRITE | PROCESS_QUERY_INFORMATION));
   if (!process) { log("PATCHOM open-failed\n"); return false; }
   // The client does not call through d3d11's shared table: its context uses a
   // heap copy, and patching the module's table changes nothing (measured - the
   // counter stayed at zero with both slots written).  Find the live table by
   // its three known entries: slot 32, slot 33 and slot 53 must all be this
   // build's d3d11 code.
   const std::uint64_t hook = static_cast<std::uint64_t>(imageBase) + hookRva;
   // Either body may already sit in a slot from an earlier call, so accept any
   // address inside this image rather than only the body being installed now.
   const std::uint64_t imageLow = static_cast<std::uint64_t>(imageBase);
   const std::uint64_t imageHigh = imageLow + nt.OptionalHeader.SizeOfImage;
   const auto ours = [&](std::uint64_t value) {
      return value >= imageLow && value < imageHigh;
   };
   std::uint64_t slotAddress = 0;
   const std::size_t chunk = 0x100000;
   const auto scan_table = [&](bool privateWritableOnly, const char *pass) {
      std::uint64_t foundSlot = 0;
      std::size_t scanned = 0;
      std::size_t regions = 0;
      MEMORY_BASIC_INFORMATION mbi{};
      std::uintptr_t cursor = 0;
      std::vector<std::uint8_t> block;
      while (foundSlot == 0 && cursor < (1ULL << 47)
             && VirtualQueryEx(process.get(), reinterpret_cast<LPCVOID>(cursor), &mbi,
                   sizeof(mbi)) != 0) {
         const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
         const std::size_t size = mbi.RegionSize;
         if (size == 0) break;
         const DWORD protect = mbi.Protect & 0xFF;
         const bool writable = protect == PAGE_READWRITE || protect == PAGE_WRITECOPY
            || protect == PAGE_EXECUTE_READWRITE || protect == PAGE_EXECUTE_WRITECOPY;
         const bool readable = mbi.State == MEM_COMMIT
            && (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0;
         const bool selected = privateWritableOnly
            ? readable && mbi.Type == MEM_PRIVATE && writable
            : readable;
         if (selected && size >= sizeof(std::uint64_t)) {
            ++regions;
            for (std::size_t offset = 0; offset + 8 <= size && foundSlot == 0;
                 offset += chunk) {
               const std::size_t want = std::min<std::size_t>(chunk, size - offset);
               block.resize(want);
               SIZE_T readBytes = 0;
               if (!ReadProcessMemory(process.get(),
                      reinterpret_cast<LPCVOID>(base + offset), block.data(), want,
                      &readBytes) || readBytes < 8) {
                  continue;
               }
               scanned += readBytes;
               for (std::size_t i = 0; i + 8 <= readBytes; i += 8) {
                  std::uint64_t value = 0;
                  std::memcpy(&value, block.data() + i, sizeof(value));
                  // Anchor on the clear entry, which is never patched.  Slots 32 and
                  // 33 may already hold our body from an earlier call, so either the
                  // original or the hook is accepted there.
                  if (value != clientClear) continue;
                  const std::uint64_t hit = base + offset + i;
                  if (hit < 0x1A8) continue;
                  const std::uint64_t candidate = hit - 0x1A8;
                  std::uint64_t om32 = 0;
                  std::uint64_t om33 = 0;
                  if (ReadProcessMemory(process.get(),
                         reinterpret_cast<LPCVOID>(candidate + 0x100), &om32, 8, nullptr)
                      && ReadProcessMemory(process.get(),
                         reinterpret_cast<LPCVOID>(candidate + 0x108), &om33, 8, nullptr)
                      // One slot may hold a zero left by an earlier bad seed, so a
                      // match on either OM entry is enough.
                      && (om32 == clientOm32 || ours(om32) || om33 == clientOm
                         || ours(om33))) {
                     foundSlot = candidate + slotIndex * 8;
                     break;
                  }
               }
            }
         }
         const std::uintptr_t next = base + size;
         cursor = next > base ? next : base + 0x1000;
      }
      log("PATCHOM table-scan pass=%s bytes=%llu regions=%zu found=%u\n", pass,
         static_cast<unsigned long long>(scanned), regions, foundSlot != 0 ? 1U : 0U);
      return foundSlot;
   };
   slotAddress = scan_table(true, "private");
   if (slotAddress == 0) slotAddress = scan_table(false, "full");
   if (slotAddress == 0) {
      log("PATCHOM slot-not-found om=0x%llx\n",
         static_cast<unsigned long long>(clientOm));
      return false;
   }
   std::uint64_t original = 0;
   SIZE_T got = 0;
   if (!ReadProcessMemory(process.get(), reinterpret_cast<LPCVOID>(slotAddress),
          &original, sizeof(original), &got) || got != sizeof(original)) {
      log("PATCHOM slot-unreadable 0x%llx\n",
         static_cast<unsigned long long>(slotAddress));
      return false;
   }
   // Already patched: the scan can find a table this run (or a previous one) has
   // written, and re-applying the hook there is pointless.  It also used to write
   // the seed again, which is what a re-arm did every five seconds - and one of
   // those runs faulted inside the injector (0xC0000005).
   const std::uint64_t moduleOriginal = clientD3d11 + (localSlot - localBase);
   const bool alreadyPatched = original == hook;
   if (alreadyPatched) {
      log("PATCHOM index=%llu already-patched slot=0x%llx\n",
         static_cast<unsigned long long>(slotIndex),
         static_cast<unsigned long long>(slotAddress));
   } else {
      // The forward path must be the client's real entry.  The slot itself cannot
      // supply it: a second patch reads back our own body, and one run read a zero
      // the client had written.  d3d11's module table is never patched, so its entry
      // is the original.
      // localSlot was read before the local context was released: the vtable it
      // points at goes away with the object, and reading it afterwards returns zero.
      log("PATCHOM index=%llu slot-value=0x%llx module=0x%llx\n",
         static_cast<unsigned long long>(slotIndex),
         static_cast<unsigned long long>(original),
         static_cast<unsigned long long>(moduleOriginal));
   }
   original = moduleOriginal;
   if (restore) {
      const std::uint64_t back = moduleOriginal;
      if (back == 0) { log("PATCHOM restore-no-original\n"); return false; }
      DWORD oldProtect = 0;
      if (VirtualProtectEx(process.get(), reinterpret_cast<void *>(slotAddress),
             sizeof(back), PAGE_READWRITE, &oldProtect)) {
         write_remote(process.get(), reinterpret_cast<void *>(slotAddress), &back,
            sizeof(back));
         VirtualProtectEx(process.get(), reinterpret_cast<void *>(slotAddress),
            sizeof(back), oldProtect, &oldProtect);
      }
      log("PATCHOM restore index=%llu slot=0x%llx value=0x%llx\n",
         static_cast<unsigned long long>(slotIndex),
         static_cast<unsigned long long>(slotAddress),
         static_cast<unsigned long long>(back));
      // Restore the RSSetViewports slot too when this build patched it there.
      if (moduleRs != 0 && slotAddress >= slotIndex * 8) {
         const std::uint64_t rsSlot = slotAddress - slotIndex * 8 + 44 * 8;
         std::uint64_t currentRs = 0;
         if (read_remote(process.get(), reinterpret_cast<void *>(rsSlot), &currentRs, sizeof(currentRs))
             && currentRs != moduleRs) {
            DWORD rsOld = 0;
            if (VirtualProtectEx(process.get(), reinterpret_cast<void *>(rsSlot),
                   sizeof(moduleRs), PAGE_READWRITE, &rsOld)) {
               write_remote(process.get(), reinterpret_cast<void *>(rsSlot), &moduleRs, sizeof(moduleRs));
               VirtualProtectEx(process.get(), reinterpret_cast<void *>(rsSlot),
                  sizeof(moduleRs), rsOld, &rsOld);
               FlushInstructionCache(process.get(), reinterpret_cast<void *>(rsSlot), sizeof(moduleRs));
               log("PATCHOM restore rs-slot=0x%llx value=0x%llx\n",
                  static_cast<unsigned long long>(rsSlot),
                  static_cast<unsigned long long>(moduleRs));
            }
         }
      }
      // Restore the PSSetShader slot (slot 9) when this build patched it.
      if (modulePs != 0 && slotAddress >= slotIndex * 8) {
         const std::uint64_t psSlot = slotAddress - slotIndex * 8 + 9 * 8;
         std::uint64_t currentPs = 0;
         if (read_remote(process.get(), reinterpret_cast<void *>(psSlot), &currentPs, sizeof(currentPs))
             && currentPs != modulePs) {
            DWORD psOld = 0;
            if (VirtualProtectEx(process.get(), reinterpret_cast<void *>(psSlot),
                   sizeof(modulePs), PAGE_READWRITE, &psOld)) {
               write_remote(process.get(), reinterpret_cast<void *>(psSlot), &modulePs, sizeof(modulePs));
               VirtualProtectEx(process.get(), reinterpret_cast<void *>(psSlot),
                  sizeof(modulePs), psOld, &psOld);
               FlushInstructionCache(process.get(), reinterpret_cast<void *>(psSlot), sizeof(modulePs));
               log("PATCHOM restore ps-slot=0x%llx value=0x%llx\n",
                  static_cast<unsigned long long>(psSlot),
                  static_cast<unsigned long long>(modulePs));
            }
         }
      }
      // The Present slots are this image's too: leaving them behind would point
      // the client at a stub that a later re-arm replaces, and colour would come
      // from a dead bridge.
      DWORD presentRva = 0;
      std::uint64_t previousPresent = 0;
      std::uint64_t unusedOriginal = 0;
      std::vector<std::uint64_t> presentSlots;
      if (find_export_rva(laidOut.data(), laidOut.size(), nt, "DxCachePresentHook", presentRva)) {
         std::uint64_t previousSeed[7]{};
         if (read_remote(process.get(), reinterpret_cast<void *>(imageBase + seedRva),
                previousSeed, sizeof(previousSeed))) {
            previousPresent = previousSeed[4];
         }
         if (previousPresent != 0
             && find_present_tables(process.get(), pid, presentSlots, &unusedOriginal,
                   static_cast<std::uint64_t>(imageBase) + presentRva) != 0) {
            apply_present_tables(process.get(), presentSlots, previousPresent);
         }
      }
      return true;
   }
   // Colour at Present, MV's shape: the stub's Present body copies the presented
   // back buffer.  The tables are identified exactly - slot 8 equals the Present
   // the client's own dxgi exports - before anything is written.  The seed has
   // to carry the forward address first: the hook must never be live with a zero
   // original behind it, or the next Present answers E_FAIL and the client dies.
   DWORD presentHookRva = 0;
   std::vector<std::uint64_t> presentSlots;
   std::uint64_t originalPresent = 0;
   // Bring-up isolation: a run can arm one hook at a time so a fault is named.
   wchar_t isolate[8]{};
   const bool skipPresent =
      GetEnvironmentVariableW(L"PRISMSHADE_SKIP_PRESENT", isolate, 8) != 0;
   const bool havePresentHook = !skipPresent && find_export_rva(
      laidOut.data(), laidOut.size(), nt, "DxCachePresentHook", presentHookRva);
   if (havePresentHook) {
      find_present_tables(process.get(), pid, presentSlots, &originalPresent);
   } else {
      log("PATCHOM present export-missing\n");
   }
   DWORD rsHookRva = 0;
   const bool skipRsView = GetEnvironmentVariableW(L"PRISMSHADE_SKIP_RSVIEW", isolate, 8) != 0;
   const bool haveRsHook = !skipRsView && find_export_rva(
      laidOut.data(), laidOut.size(), nt, "DxCacheRsSetViewports", rsHookRva);
   DWORD psHookRva = 0;
   const bool havePsHook = find_export_rva(
      laidOut.data(), laidOut.size(), nt, "DxCachePsHook", psHookRva);
   std::uintptr_t bridge = 0;
   DWORD bridgeBytes = 0;
   const bool haveBridge = manual_map_bridge_address(pid, &bridge, &bridgeBytes)
      && bridge != 0;
   bool seedWritten = false;
   bool previousChain = false;
   if (haveBridge) {
      // A re-arm can run while the hook is already live.  If a scan found no table
      // (slot 8 is now our body), the forward address has to be carried over:
      // zeroing it under a live hook answers E_FAIL on the next Present.
      std::uint64_t previousSeed[7]{};
      const bool haveSeed = read_remote(process.get(),
         reinterpret_cast<void *>(imageBase + seedRva), previousSeed, sizeof(previousSeed));
      previousChain = haveSeed && previousSeed[3] != 0;
      const std::uint64_t forward = originalPresent != 0 ? originalPresent
         : haveSeed ? previousSeed[4] : 0;
      const std::uint64_t rsForward = moduleRs != 0 ? moduleRs
         : haveSeed ? previousSeed[5] : 0;
      const std::uint64_t psForward = modulePs != 0 ? modulePs
         : haveSeed ? previousSeed[6] : 0;
      const std::uint64_t seed[7] = { static_cast<std::uint64_t>(bridge),
         static_cast<std::uint64_t>(bridgeBytes), original,
         haveSeed ? previousSeed[3] : 0, forward, rsForward, psForward };
      seedWritten = write_remote(process.get(),
         reinterpret_cast<void *>(imageBase + seedRva), seed, sizeof(seed));
      if (!seedWritten) log("PATCHOM seed-write-failed error=%lu\n", GetLastError());
   }
   // Rollback record for every live-table write below.  If no swapchain can be
   // resolved, the stub must not be left hooked: patchom returns failure and
   // the supervisor retries, while a hook installed without the stub's context
   // would run its full body against half-initialised state in the client.
   struct PatchedSlot {
      std::uint64_t address = 0;
      std::uint64_t original = 0;
      bool active = false;
   };
   PatchedSlot rsPatched;
   PatchedSlot psPatched;
   auto restore_slot = [&](const PatchedSlot &slot, const char *name) {
      if (!slot.active || slot.address == 0) return;
      DWORD oldProtect = 0;
      if (!VirtualProtectEx(process.get(),
             reinterpret_cast<void *>(static_cast<std::uintptr_t>(slot.address)),
             sizeof(slot.original), PAGE_READWRITE, &oldProtect)) {
         log("PATCHOM rollback %s protect-failed err=%lu\n", name, GetLastError());
         return;
      }
      const bool ok = write_remote(process.get(),
         reinterpret_cast<void *>(static_cast<std::uintptr_t>(slot.address)),
         &slot.original, sizeof(slot.original));
      DWORD ignored = 0;
      VirtualProtectEx(process.get(),
         reinterpret_cast<void *>(static_cast<std::uintptr_t>(slot.address)),
         sizeof(slot.original), oldProtect, &ignored);
      FlushInstructionCache(process.get(),
         reinterpret_cast<void *>(static_cast<std::uintptr_t>(slot.address)),
         sizeof(slot.original));
      log("PATCHOM rollback %s slot=0x%llx value=0x%llx ok=%u\n", name,
         static_cast<unsigned long long>(slot.address),
         static_cast<unsigned long long>(slot.original), ok ? 1U : 0U);
   };
   // Slot 44 (RSSetViewports): record the scene viewport for dynamic-resolution
   // depth.  Only live after the seed carries its forward address.
   if (haveBridge && seedWritten && haveRsHook && moduleRs != 0
       && slotAddress >= slotIndex * 8) {
      const std::uint64_t rsSlot = slotAddress - slotIndex * 8 + 44 * 8;
      const std::uint64_t rsHook = static_cast<std::uint64_t>(imageBase) + rsHookRva;
      std::uint64_t currentRs = 0;
      if (read_remote(process.get(), reinterpret_cast<void *>(rsSlot), &currentRs, sizeof(currentRs))) {
         if (currentRs == rsHook) {
            rsPatched = { rsSlot, moduleRs, true };
            log("PATCHOM rs-slot already-patched slot=0x%llx\n",
               static_cast<unsigned long long>(rsSlot));
         } else {
            DWORD rsOld = 0;
            if (VirtualProtectEx(process.get(), reinterpret_cast<void *>(rsSlot),
                   sizeof(rsHook), PAGE_READWRITE, &rsOld)) {
               const bool rsWritten = write_remote(process.get(),
                  reinterpret_cast<void *>(rsSlot), &rsHook, sizeof(rsHook));
               DWORD rsRestored = 0;
               VirtualProtectEx(process.get(), reinterpret_cast<void *>(rsSlot),
                  sizeof(rsHook), rsOld, &rsRestored);
               FlushInstructionCache(process.get(), reinterpret_cast<void *>(rsSlot), sizeof(rsHook));
               if (rsWritten) rsPatched = { rsSlot, currentRs, true };
               log("PATCHOM rs-slot=0x%llx hook=0x%llx original=0x%llx ok=%u\n",
                  static_cast<unsigned long long>(rsSlot),
                  static_cast<unsigned long long>(rsHook),
                  static_cast<unsigned long long>(moduleRs), rsWritten ? 1U : 0U);
            } else {
               log("PATCHOM rs-slot protect-failed err=%lu\n", GetLastError());
            }
         }
      }
   }
   // Slot 9 (PSSetShader): the under-UI UI boundary.  Same live-table write as
   // slot 44, only after the seed carries its forward address.
   if (haveBridge && seedWritten && havePsHook && modulePs != 0
       && slotAddress >= slotIndex * 8) {
      const std::uint64_t psSlot = slotAddress - slotIndex * 8 + 9 * 8;
      const std::uint64_t psHook = static_cast<std::uint64_t>(imageBase) + psHookRva;
      std::uint64_t currentPs = 0;
      if (read_remote(process.get(), reinterpret_cast<void *>(psSlot), &currentPs, sizeof(currentPs))) {
         if (currentPs == psHook) {
            psPatched = { psSlot, modulePs, true };
            log("PATCHOM ps-slot already-patched slot=0x%llx\n",
               static_cast<unsigned long long>(psSlot));
         } else {
            DWORD psOld = 0;
            if (VirtualProtectEx(process.get(), reinterpret_cast<void *>(psSlot),
                   sizeof(psHook), PAGE_READWRITE, &psOld)) {
               const bool psWritten = write_remote(process.get(),
                  reinterpret_cast<void *>(psSlot), &psHook, sizeof(psHook));
               DWORD psRestored = 0;
               VirtualProtectEx(process.get(), reinterpret_cast<void *>(psSlot),
                  sizeof(psHook), psOld, &psRestored);
               FlushInstructionCache(process.get(), reinterpret_cast<void *>(psSlot), sizeof(psHook));
               if (psWritten) psPatched = { psSlot, currentPs, true };
               log("PATCHOM ps-slot=0x%llx hook=0x%llx original=0x%llx ok=%u\n",
                  static_cast<unsigned long long>(psSlot),
                  static_cast<unsigned long long>(psHook),
                  static_cast<unsigned long long>(modulePs), psWritten ? 1U : 0U);
            } else {
               log("PATCHOM ps-slot protect-failed err=%lu\n", GetLastError());
            }
         }
      }
   }
   wchar_t skipOmText[8]{};
   const bool skipOmEnv = GetEnvironmentVariableW(L"PRISMSHADE_SKIP_OM", skipOmText, 8) != 0;
   const bool skipOm = alreadyPatched || skipOmEnv;
   DWORD old = 0;
   if (!skipOm && !VirtualProtectEx(process.get(), reinterpret_cast<void *>(slotAddress),
          sizeof(std::uint64_t), PAGE_READWRITE, &old)) {
      log("PATCHOM protect-failed err=%lu\n", GetLastError());
      return false;
   }
   const bool written = skipOm ? true : write_remote(process.get(),
      reinterpret_cast<void *>(slotAddress), &hook, sizeof(hook));
   DWORD restored = 0;
   if (!skipOm) {
      VirtualProtectEx(process.get(), reinterpret_cast<void *>(slotAddress),
         sizeof(std::uint64_t), old, &restored);
      FlushInstructionCache(process.get(), reinterpret_cast<void *>(slotAddress),
         sizeof(std::uint64_t));
   }
   log("PATCHOM index=%llu slot=0x%llx hook=0x%llx original=0x%llx bridge=%u ok=%u\n",
      static_cast<unsigned long long>(slotIndex),
      static_cast<unsigned long long>(slotAddress),
      static_cast<unsigned long long>(hook),
      static_cast<unsigned long long>(original), haveBridge ? 1U : 0U,
      written ? 1U : 0U);
   // The swapchain object is resolved here, after the OM slot is live.  Bring-up
   // records the chain it found in the bridge handoff; reuse it when it still
   // validates, and fall back to the whole-address-space scan otherwise.  The
   // fallback scan may fault; depth must never wait on it, which is exactly what
   // happened when this ran first - a failed scan cost the session its depth as
   // well as its colour.
   bool chainResolved = previousChain;
   if (haveBridge) {
      std::uint64_t found = 0;
      std::uint64_t handoff = 0;
      if (read_handoff_swapchain(pid, &handoff)
          && validate_handoff_swapchain(process.get(), pid, handoff,
                static_cast<std::uintptr_t>(imageBase), nt.OptionalHeader.SizeOfImage)) {
         found = handoff;
         chainResolved = true;
         log("PATCHOM swapchain reused=1 object=0x%llx\n",
            static_cast<unsigned long long>(found));
      } else {
         log("PATCHOM swapchain reused=0 scan=1 candidate=0x%llx\n",
            static_cast<unsigned long long>(handoff));
         bool scanned = manual_map_find_swapchain(pid, &found) && found != 0;
         for (int attempt = 0; attempt < 60 && !scanned; ++attempt) {
            Sleep(500);
            scanned = manual_map_find_swapchain(pid, &found) && found != 0;
            if (!scanned && attempt % 10 == 9)
               log("PATCHOM swapchain-wait attempts=%d\n", attempt + 1);
         }
         if (scanned) {
            chainResolved = true;
            log("PATCHOM swapchain-scan object=0x%llx\n",
               static_cast<unsigned long long>(found));
         } else {
            found = 0;
            log("PATCHOM swapchain not-found\n");
         }
      }
      if (found != 0) {
         std::uint64_t seed[6]{};
         if (read_remote(process.get(),
                reinterpret_cast<void *>(imageBase + seedRva), seed, sizeof(seed))) {
            seed[3] = found;
            if (write_remote(process.get(),
                   reinterpret_cast<void *>(imageBase + seedRva), seed, sizeof(seed))) {
               seedWritten = true;
               log("PATCHOM swapchain object=0x%llx\n",
                  static_cast<unsigned long long>(found));
            }
         }
      }
   }   // Last, and only with the seed in place: a hook that went live before
   // gHostSeed.originalPresent was written would answer E_FAIL on the first
   // Present and take the client with it.  Without a swapchain the stub's
   // Present body has nothing to publish, so the hook stays unarmed.
   if (!chainResolved) {
      // Do not leave our full OM/viewport/shader bodies live in a client whose
      // chain never resolved; the supervisor will retry once the client is up.
      const bool omOwned = written && (!skipOmEnv || alreadyPatched);
      restore_slot(rsPatched, "rs");
      restore_slot(psPatched, "ps");
      if (omOwned) {
         PatchedSlot omSlot{ slotAddress, original, true };
         restore_slot(omSlot, "om");
      }
      log("PATCHOM rollback no-chain written=%u om=%d rs=%d ps=%d\n",
         written ? 1U : 0U, omOwned ? 1 : 0, rsPatched.active ? 1 : 0,
         psPatched.active ? 1 : 0);
   } else if (written && havePresentHook && seedWritten && !presentSlots.empty()) {
      apply_present_tables(process.get(), presentSlots,
         static_cast<std::uint64_t>(imageBase) + presentHookRva);
   }
   return written && chainResolved;
}

bool manual_map(HANDLE process, const std::filesystem::path &dllPath, bool start)
{
   const DWORD pid = GetProcessId(process);
   if (pid == 0) {
      log("MANUALMAP process-id-unavailable error=%lu\n", GetLastError());
      return false;
   }
   return map_internal(process, pid, dllPath, start);
}

bool manual_map_pid(DWORD pid, const std::filesystem::path &dllPath, bool start,
                    std::uint64_t expectedCreation, bool bringUp)
{
   g_bringUp = bringUp;
   if (pid == 0) return false;

   // Identity check on a short-lived, low-access handle.
   if (expectedCreation != 0) {
      Handle query(nt::open_process(pid, PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE));
      if (!query) return false;
      FILETIME created{}, exited{}, kernel{}, user{};
      std::uint64_t observed = 0;
      if (!GetProcessTimes(query.get(), &created, &exited, &kernel, &user)) return false;
      std::memcpy(&observed, &created, sizeof(observed));
      if (observed != expectedCreation) {
         log("MANUALMAP target-process-changed pid=%lu\n", pid);
         return false;
      }
   }

   // Minimal injection rights plus SYNCHRONIZE so the entry wait can notice a
   // target that exits mid-map instead of sitting out the whole timeout.
   Handle process(nt::open_process(pid,
      PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE
      | PROCESS_QUERY_INFORMATION | PROCESS_DUP_HANDLE | SYNCHRONIZE));
   if (!process) {
      log("MANUALMAP open-failed pid=%lu error=%lu\n", pid, GetLastError());
      return false;
   }
   return map_internal(process.get(), pid, dllPath, start);
}

bool manual_map_bridge_address(DWORD pid, std::uintptr_t *address, DWORD *size)
{
   if (address == nullptr || size == nullptr) return false;
   const std::uint64_t creation = process_creation_time(pid);
   const auto found = bridgePages.find(pid);
   if (found != bridgePages.end()) {
      if (creation != 0 && found->second.creation == creation) {
         *address = found->second.base;
         *size = found->second.size;
         return true;
      }
      bridgePages.erase(found);
   }
   // A bridge can also come from a delivery that this process did not perform -
   // the loader route commits its own page and leaves the address in a file
   // beside the other handoff records.
   std::uintptr_t base = 0;
   DWORD bytes = 0;
   if (!read_bridge_handoff(pid, &base, &bytes, nullptr)) return false;
   *address = base;
   *size = bytes;
   return true;
}

bool manual_map_progress_address(DWORD pid, std::uintptr_t *address)
{
   if (address == nullptr) return false;
   const auto found = progressWords.find(pid);
   if (found == progressWords.end()) return false;
   const std::uint64_t creation = process_creation_time(pid);
   if (creation == 0 || found->second.creation != creation) return false;
   *address = found->second.base;
   return true;
}

} // namespace prismshade::windows

namespace prismshade::windows {

bool manual_map_rearm_clear(DWORD pid)
{
   if (!gRearmReady || pid == 0 || pid != gRearmPid) return false;
   // A pid is not an identity: after a recycle this would patch the address in
   // an unrelated process.
   if (gRearmCreation == 0 || process_creation_time(pid) != gRearmCreation) {
      log("MANUALMAP rearm: pid reused\n");
      return false;
   }
   HANDLE process = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
      FALSE, pid);
   if (process == nullptr) {
      log("MANUALMAP rearm: open failed\n");
      return false;
   }
   DWORD previous = 0;
   bool ok = protect_remote(process, gRearmEntry, sizeof(gRearmPatch),
      PAGE_EXECUTE_READWRITE, &previous);
   if (ok) {
      // Same freeze and rollback as the first patch: a half-written prologue is
      // worse than no patch.
      ProcessSuspension freeze(process);
      const bool tail = write_remote(process,
         static_cast<unsigned char *>(gRearmEntry) + 2, gRearmPatch + 2, 10);
      ok = tail && write_remote(process, gRearmEntry, gRearmPatch, 2);
      if (!ok) write_remote(process, gRearmEntry, gRearmOriginal, sizeof(gRearmOriginal));
   }
   if (ok || previous != 0) protect_remote(process, gRearmEntry, sizeof(gRearmPatch), previous);
   CloseHandle(process);
   log("MANUALMAP rearm: clear entry %s\n", ok ? "armed" : "failed");
   return ok;
}

bool manual_map_find_swapchain(DWORD pid, std::uint64_t *swapchain)
{
   if (swapchain != nullptr) *swapchain = 0;
   HANDLE process = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, pid);
   if (process == nullptr) {
      log("MANUALMAP find-swapchain open-failed error=%lu\x0a", GetLastError());
      return false;
   }
   DWORD64 object = 0;
   DWORD64 present = 0;
   // The scan walks the target's address space, and a region that changes between
   // the query and the read faults.  It must not take the injector with it: a
   // failed discovery means "seed nothing and carry on", not "no depth at all".
   __try {
      present = discover_remote_present(process, pid, &object);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      log("MANUALMAP find-swapchain faulted code=%08lx\x0a",
         static_cast<unsigned long>(GetExceptionCode()));
      present = 0;
      object = 0;
   }
   CloseHandle(process);
   if (present == 0 || object == 0) return false;
   if (swapchain != nullptr) *swapchain = object;
   return true;
}

bool manual_map_detection_triggered()
{
   return g_detectionTriggered;
}

std::uint32_t manual_map_detection_exit_code()
{
   return detection::kExitCode;
}

const wchar_t *manual_map_detection_message()
{
   return detection::kMessage;
}

void manual_map_clear_detection()
{
   g_detectionTriggered = false;
}

}   // namespace prismshade::windows
