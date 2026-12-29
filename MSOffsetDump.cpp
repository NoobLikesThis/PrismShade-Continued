#include "../platform/MSWin32.h"
#include "MSOffsetDump.h"
#include "../bridge/MSBridgeLayout.h"
#include "MSManualMap.h"

#include <tlhelp32.h>
#include <cstdio>
#include <cwchar>
#include <vector>
#include <string>

namespace prismshade::windows {

// ============================================================================
// offsets.json is written and read by this module.  The Rust side
// (launcher/src-tauri/src/offsets.rs) parses the same file, so field names and
// the hex-string encoding must match exactly:
//
//   {"format":5,"client_stamp":"0x..","client_size":"0x..",
//    "om_forward_rva":"0x..","om_clear_rva":"0x..",
//    "visual_engine_rva":"0x..","visual_engine_view_matrix":"0x..",
//    "client_dll_size":"0x.."}
// ============================================================================

namespace {

std::uintptr_t module_base_in(DWORD process, const wchar_t *name)
{
   Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, process));
   if (!snapshot) return 0;
   MODULEENTRY32W entry{};
   entry.dwSize = sizeof(entry);
   if (!Module32FirstW(snapshot.get(), &entry)) return 0;
   do {
      if (_wcsicmp(entry.szModule, name) == 0 ||
          _wcsicmp(entry.szExePath, name) == 0)
         return reinterpret_cast<std::uintptr_t>(entry.modBaseAddr);
   } while (Module32NextW(snapshot.get(), &entry));
   return 0;
}

// PE identity (SizeOfImage + TimeDateStamp) read from the target image headers.
// Matches the reader in launcher offsets.rs: stamp at NT-header offset 8, magic
// at 24, SizeOfImage at 80 (PE32+, magic 0x20b).
bool pe_identity(HANDLE process, std::uintptr_t base, std::uint64_t *sizeOut,
                 std::uint32_t *stampOut)
{
   std::uint8_t dos[0x40]{};
   SIZE_T got = 0;
   if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base), dos, sizeof(dos), &got)
       || got != sizeof(dos))
      return false;
   if (dos[0] != 'M' || dos[1] != 'Z') return false;
   const std::uint32_t peOff = *reinterpret_cast<const std::uint32_t *>(&dos[0x3c]);
   std::uint8_t nt[84]{};
   if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + peOff), nt, sizeof(nt), &got)
       || got != sizeof(nt))
      return false;
   if (nt[0] != 'P' || nt[1] != 'E' || nt[2] != 0 || nt[3] != 0) return false;
   const std::uint16_t magic = *reinterpret_cast<const std::uint16_t *>(&nt[24]);
   if (magic != 0x20b) return false; // PE32+ only; a 32-bit client cannot be armed.
   *stampOut = *reinterpret_cast<const std::uint32_t *>(&nt[8]);
   *sizeOut = *reinterpret_cast<const std::uint32_t *>(&nt[80]);
   return true;
}

std::wstring last_error_w(const char *what)
{
   wchar_t buffer[256]{};
   const DWORD error = GetLastError();
   FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error,
                  MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), buffer,
                  static_cast<DWORD>(std::size(buffer)), nullptr);
   std::wstring out(what);
   out += L": ";
   out += buffer;
   return out;
}

bool read_u64(HANDLE process, std::uintptr_t address, std::uint64_t *out)
{
   SIZE_T got = 0;
   return ReadProcessMemory(process, reinterpret_cast<LPCVOID>(address), out, sizeof(*out), &got)
          && got == sizeof(*out);
}

// Appends one hex u64 field to offsets.json.
void write_hex_field(std::FILE *file, bool &first, const char *key, std::uint64_t value)
{
   if (!first) std::fputc(',', file);
   first = false;
   std::fputc('\n', file);
   std::fprintf(file, "  \"%s\": \"0x%llx\"", key,
                static_cast<unsigned long long>(value));
}

// Appends one string field to offsets.json.
void write_str_field(std::FILE *file, bool &first, const char *key,
                     const std::wstring &value)
{
   if (!first) std::fputc(',', file);
   first = false;
   std::fputc('\n', file);
   std::fprintf(file, "  \"%s\": \"", key);
   for (wchar_t ch : value) {
      if (ch == L'\\') std::fputs("\\\\", file);
      else if (ch == L'"') std::fputs("\\\"", file);
      else if (ch == L'\n') std::fputs("\\n", file);
      else if (ch == L'\r') std::fputs("\\r", file);
      else if (ch < 0x20) std::fprintf(file, "\\u%04x", ch);
      else std::fputc(static_cast<char>(ch & 0x7f), file);
   }
   std::fputc('"', file);
}

bool write_offsets_json(const std::filesystem::path &path, const OffsetDump &dump)
{
   FILE *file = _wfopen(path.c_str(), L"w, ccs=UTF-8");
   if (!file) file = _wfopen(path.c_str(), L"w");
   if (!file) return false;
   bool first = true;
   std::fputc('{', file);
   write_hex_field(file, first, "format", dump.format);
   write_hex_field(file, first, "client_stamp", dump.clientTimestamp);
   write_hex_field(file, first, "client_size", dump.clientSize);
   write_hex_field(file, first, "om_forward_rva", dump.omForwardRva);
   write_hex_field(file, first, "om_clear_rva", dump.omClearRva);
   write_hex_field(file, first, "visual_engine_rva", dump.visualEngineRva);
   write_hex_field(file, first, "visual_engine_view_matrix", dump.visualEngineViewMatrix);
   write_hex_field(file, first, "client_dll_size", dump.clientDllSize);
   write_str_field(file, first, "client_name", dump.clientName);
   std::fputc('\n', file);
   std::fputc('}', file);
   std::fputc('\n', file);
   const int ok = std::fflush(file) == 0 && std::fclose(file) == 0;
   return ok;
}

// Minimal reader for the flat offsets.json object: locates a key and returns the
// raw value token (a quoted string or a number).
bool json_field(const std::string &text, const char *key, std::string &outValue)
{
   const std::string search = "\"" + std::string(key) + "\"";
   const size_t pos = text.find(search);
   if (pos == std::string::npos) return false;
   const size_t colon = text.find(':', pos + search.size());
   if (colon == std::string::npos) return false;
   size_t at = colon + 1;
   while (at < text.size() && (text[at] == ' ' || text[at] == '\t' || text[at] == '\n'
                               || text[at] == '\r'))
      ++at;
   if (at >= text.size()) return false;
   if (text[at] == '"') {
      ++at;
      const size_t end = text.find('"', at);
      if (end == std::string::npos) return false;
      outValue.assign(text, at, end - at);
      return true;
   }
   size_t end = at;
   while (end < text.size() && (std::isdigit(static_cast<unsigned char>(text[end]))
                                || text[end] == '-' || text[end] == '+'))
      ++end;
   if (end == at) return false;
   outValue.assign(text, at, end - at);
   return true;
}

std::uint64_t parse_hex_u64(const std::string &text)
{
   if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
      try { return std::stoull(text.substr(2), nullptr, 16); } catch (...) { return 0; }
   }
   try { return std::stoull(text, nullptr, 16); } catch (...) { return 0; }
}

bool load_offsets_file(const std::filesystem::path &path, OffsetDump *out)
{
   std::FILE *file = _wfopen(path.c_str(), L"r, ccs=UTF-8");
   if (!file) file = _wfopen(path.c_str(), L"r");
   if (!file) return false;
   std::string text;
   char buffer[4096];
   size_t got = 0;
   while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
      text.append(buffer, got);
   std::fclose(file);

   std::string value;
   if (json_field(text, "format", value)) out->format = static_cast<std::uint32_t>(parse_hex_u64(value));
   if (json_field(text, "client_stamp", value)) out->clientTimestamp = static_cast<std::uint32_t>(parse_hex_u64(value));
   if (json_field(text, "client_size", value)) out->clientSize = parse_hex_u64(value);
   if (json_field(text, "om_forward_rva", value)) out->omForwardRva = parse_hex_u64(value);
   if (json_field(text, "om_clear_rva", value)) out->omClearRva = parse_hex_u64(value);
   if (json_field(text, "visual_engine_rva", value)) out->visualEngineRva = parse_hex_u64(value);
   if (json_field(text, "visual_engine_view_matrix", value))
      out->visualEngineViewMatrix = parse_hex_u64(value);
   if (json_field(text, "client_dll_size", value)) out->clientDllSize = parse_hex_u64(value);
   return true;
}

void write_offsets_h(const std::filesystem::path &path, const OffsetDump &dump)
{
   FILE *file = _wfopen(path.c_str(), L"w, ccs=UTF-8");
   if (!file) file = _wfopen(path.c_str(), L"w");
   if (!file) return;
   std::fprintf(file, "#pragma once\n");
   std::fprintf(file, "// Offsets harvested by `prismshade-injector.exe dump`.\n");
   std::fprintf(file, "// Do not edit by hand; regenerate with the dump command.\n");
   std::fprintf(file, "#include \"MSOffsetDump.h\"\n\n");
   std::fprintf(file, "namespace prismshade::windows {\n");
   std::fprintf(file, "inline OffsetDump harvested_offsets() {\n");
   std::fprintf(file, "   OffsetDump d{};\n");
   std::fprintf(file, "   d.format = %u;\n", dump.format);
   std::fprintf(file, "   d.clientSize = 0x%llx;\n",
                static_cast<unsigned long long>(dump.clientSize));
   std::fprintf(file, "   d.clientTimestamp = 0x%08lx;\n",
                static_cast<unsigned long>(dump.clientTimestamp));
   std::fprintf(file, "   d.clientDllSize = 0x%llx;\n",
                static_cast<unsigned long long>(dump.clientDllSize));
   std::fprintf(file, "   d.clientDllTimestamp = 0x%08lx;\n",
                static_cast<unsigned long>(dump.clientDllTimestamp));
   std::fprintf(file, "   d.dxgiSize = 0x%llx;\n",
                static_cast<unsigned long long>(dump.dxgiSize));
   std::fprintf(file, "   d.dxgiTimestamp = 0x%08lx;\n",
                static_cast<unsigned long>(dump.dxgiTimestamp));
   std::fprintf(file, "   d.d3d11Size = 0x%llx;\n",
                static_cast<unsigned long long>(dump.d3d11Size));
   std::fprintf(file, "   d.d3d11Timestamp = 0x%08lx;\n",
                static_cast<unsigned long>(dump.d3d11Timestamp));
   std::fprintf(file, "   d.omAnchorSlot = %u;\n", dump.omAnchorSlot);
   std::fprintf(file, "   d.omForwardSlot = %u;\n", dump.omForwardSlot);
   std::fprintf(file, "   d.omTableObject = 0x%llx;\n",
                static_cast<unsigned long long>(dump.omTableObject));
   std::fprintf(file, "   d.omClearRva = 0x%llx;\n",
                static_cast<unsigned long long>(dump.omClearRva));
   std::fprintf(file, "   d.omForwardRva = 0x%llx;\n",
                static_cast<unsigned long long>(dump.omForwardRva));
   std::fprintf(file, "   d.presentRva = 0x%llx;\n",
                static_cast<unsigned long long>(dump.presentRva));
   std::fprintf(file, "   d.swapchainObject = 0x%llx;\n",
                static_cast<unsigned long long>(dump.swapchainObject));
   std::fprintf(file, "   d.wrapperObject = 0x%llx;\n",
                static_cast<unsigned long long>(dump.wrapperObject));
   std::fprintf(file, "   d.wrapperTableRva = 0x%llx;\n",
                static_cast<unsigned long long>(dump.wrapperTableRva));
   std::fprintf(file, "   d.visualEngineRva = 0x%llx;\n",
                static_cast<unsigned long long>(dump.visualEngineRva));
   std::fprintf(file, "   d.visualEngineViewMatrix = 0x%llx;\n",
                static_cast<unsigned long long>(dump.visualEngineViewMatrix));
   std::fprintf(file, "   return d;\n");
   std::fprintf(file, "}\n");
   std::fprintf(file, "} // namespace prismshade::windows\n");
   std::fflush(file);
   std::fclose(file);
}

bool copy_kit_binary(const std::filesystem::path &kitDir,
                     const std::filesystem::path &outDir, const wchar_t *name)
{
   const std::filesystem::path source = kitDir / name;
   if (!std::filesystem::is_regular_file(source)) return true; // absent is fine
   const std::filesystem::path destination = outDir / name;
   std::error_code ec;
   std::filesystem::copy_file(source, destination,
                              std::filesystem::copy_options::overwrite_existing, ec);
   return !ec;
}

// Injector module directory: where the kit binaries live beside the loader.
std::filesystem::path injector_directory()
{
   wchar_t module[MAX_PATH]{};
   if (GetModuleFileNameW(nullptr, module, MAX_PATH) == 0) return {};
   return std::filesystem::path(module).parent_path();
}

} // namespace

// ============================================================================
// Public API
// ============================================================================

bool dump_offsets(std::uint32_t pid, const std::filesystem::path &outDirectory,
                  std::wstring *error, bool shipKit)
{
   if (error) error->clear();

   Handle process(OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION
                                  | PROCESS_QUERY_INFORMATION,
                              FALSE, pid));
   if (!process) {
      if (error) *error = last_error_w(L"open client process");
      return false;
   }

   OffsetDump dump{};
   dump.format = 5;

   // Client executable identity (build key).
   const std::uintptr_t clientBase = module_base_in(pid, L"RobloxPlayerBeta.exe");
   if (clientBase != 0) {
      dump.clientBase = clientBase;
      if (!pe_identity(process.get(), clientBase, &dump.clientSize, &dump.clientTimestamp)) {
         dump.clientSize = 0;
         dump.clientTimestamp = 0;
      }
      std::error_code ec;
      std::filesystem::path image;
      // module_base_in only returns the address; re-walk to capture the name.
      Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid));
      if (snapshot) {
         MODULEENTRY32W entry{};
         entry.dwSize = sizeof(entry);
         if (Module32FirstW(snapshot.get(), &entry)) {
            do {
               if (reinterpret_cast<std::uintptr_t>(entry.modBaseAddr) == clientBase) {
                  std::wcsncpy(dump.clientName, entry.szModule,
                               std::size(dump.clientName) - 1);
                  break;
               }
            } while (Module32NextW(snapshot.get(), &entry));
         }
      }
   }

   // Client DLL identity (RobloxPlayerBeta.dll).
   const std::uintptr_t clientDllBase = module_base_in(pid, L"RobloxPlayerBeta.dll");
   if (clientDllBase != 0) {
      if (!pe_identity(process.get(), clientDllBase, &dump.clientDllSize,
                       &dump.clientDllTimestamp)) {
         dump.clientDllSize = 0;
         dump.clientDllTimestamp = 0;
      }
   }

   // Renderer module identities (durable build identity).
   const std::uintptr_t dxgiBase = module_base_in(pid, L"dxgi.dll");
   if (dxgiBase != 0) {
      dump.dxgiBase = dxgiBase;
      pe_identity(process.get(), dxgiBase, &dump.dxgiSize, &dump.dxgiTimestamp);
   }
   const std::uintptr_t d3d11Base = module_base_in(pid, L"d3d11.dll");
   if (d3d11Base != 0) {
      dump.d3d11Base = d3d11Base;
      pe_identity(process.get(), d3d11Base, &dump.d3d11Size, &dump.d3d11Timestamp);
   }

   // Live route from the bridge page.  The bridge handoff record lives in %TEMP%
   // and is written by whichever process mapped the stub; the dump runs only
   // after the launcher has confirmed the bridge is live and armed.
   std::uintptr_t bridgeBase = 0;
   DWORD bridgeBytes = 0;
   if (read_bridge_handoff(pid, &bridgeBase, &bridgeBytes, nullptr) && bridgeBase != 0) {
      std::uint64_t omTable = 0;
      std::uint64_t omClear = 0;
      std::uint64_t omOriginal = 0;
      std::uint64_t visualEngineRva = 0;
      std::uint64_t visualEngineViewMatrix = 0;
      bool gotTable = read_u64(process.get(), bridgeBase + psbridge::kOmTable, &omTable);
      bool gotClear = read_u64(process.get(), bridgeBase + psbridge::kOmClear, &omClear);
      bool gotOriginal = read_u64(process.get(), bridgeBase + psbridge::kOmOriginal, &omOriginal);
      bool gotVeRva = read_u64(process.get(), bridgeBase + psbridge::kVisualEngineRva, &visualEngineRva);
      bool gotVeVm = read_u64(process.get(), bridgeBase + psbridge::kVisualEngineViewMatrix,
                              &visualEngineViewMatrix);
      if (gotTable) dump.omTableObject = omTable;
      if (gotClear && d3d11Base != 0)
         dump.omClearRva = static_cast<std::uint64_t>(omClear) - d3d11Base;
      if (gotOriginal && d3d11Base != 0)
         dump.omForwardRva = static_cast<std::uint64_t>(omOriginal) - d3d11Base;
      if (gotVeRva) dump.visualEngineRva = visualEngineRva;
      if (gotVeVm) dump.visualEngineViewMatrix = visualEngineViewMatrix;
   }

   // Persist.
   std::error_code ec;
   std::filesystem::create_directories(outDirectory, ec);
   if (ec) {
      if (error) *error = last_error_w(L"create output directory");
      return false;
   }
   const std::filesystem::path jsonPath = outDirectory / L"offsets.json";
   if (!write_offsets_json(jsonPath, dump)) {
      if (error) *error = last_error_w(L"write offsets.json");
      return false;
   }
   write_offsets_h(outDirectory / L"offsets.h", dump);

   if (shipKit) {
      const std::filesystem::path kitDir = injector_directory();
      copy_kit_binary(kitDir, outDirectory, L"prismshade-injector.exe");
      copy_kit_binary(kitDir, outDirectory, L"overlay.exe");
   }

   return true;
}

bool load_offsets(const std::filesystem::path &path, OffsetDump *out, std::wstring *error)
{
   if (error) error->clear();
   if (!out) return false;
   *out = OffsetDump{};
   if (!load_offsets_file(path, out)) {
      if (error) *error = L"could not read offsets file";
      return false;
   }
   return true;
}

bool offsets_complete(const OffsetDump &dump)
{
   return dump.format >= 5
          && dump.clientSize != 0 && dump.clientTimestamp != 0
          && dump.clientName[0] != L'\0'
          && dump.clientDllSize != 0 && dump.clientDllTimestamp != 0
          && dump.dxgiSize != 0 && dump.dxgiTimestamp != 0
          && dump.d3d11Size != 0 && dump.d3d11Timestamp != 0
          && dump.omClearRva != 0 && dump.omForwardRva != 0
          && dump.visualEngineRva != 0 && dump.visualEngineViewMatrix != 0;
}

bool offsets_match_build(const OffsetDump &dump, std::uint32_t pid)
{
   Handle process(OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION
                                  | PROCESS_QUERY_INFORMATION,
                              FALSE, pid));
   if (!process) return false;

   const std::uintptr_t clientBase = module_base_in(pid, L"RobloxPlayerBeta.exe");
   if (clientBase == 0) return false;
   std::uint64_t size = 0;
   std::uint32_t stamp = 0;
   if (!pe_identity(process.get(), clientBase, &size, &stamp)) return false;
   if (size != dump.clientSize || stamp != dump.clientTimestamp) return false;

   const std::uintptr_t clientDllBase = module_base_in(pid, L"RobloxPlayerBeta.dll");
   if (clientDllBase != 0) {
      std::uint64_t dllSize = 0;
      std::uint32_t dllStamp = 0;
      if (pe_identity(process.get(), clientDllBase, &dllSize, &dllStamp)) {
         if (dllSize != dump.clientDllSize || dllStamp != dump.clientDllTimestamp)
            return false;
      } else if (dump.clientDllSize != 0 || dump.clientDllTimestamp != 0) {
         return false;
      }
   }

   const std::uintptr_t dxgiBase = module_base_in(pid, L"dxgi.dll");
   if (dxgiBase != 0) {
      std::uint64_t dxgiSize = 0;
      std::uint32_t dxgiStamp = 0;
      if (pe_identity(process.get(), dxgiBase, &dxgiSize, &dxgiStamp)) {
         if (dxgiSize != dump.dxgiSize || dxgiStamp != dump.dxgiTimestamp) return false;
      }
   }
   const std::uintptr_t d3d11Base = module_base_in(pid, L"d3d11.dll");
   if (d3d11Base != 0) {
      std::uint64_t d3d11Size = 0;
      std::uint32_t d3d11Stamp = 0;
      if (pe_identity(process.get(), d3d11Base, &d3d11Size, &d3d11Stamp)) {
         if (d3d11Size != dump.d3d11Size || d3d11Stamp != dump.d3d11Timestamp) return false;
      }
   }
   return true;
}

bool client_build_identity(std::uint32_t pid, std::uint64_t *size, std::uint32_t *stamp)
{
   if (!size || !stamp) return false;
   *size = 0;
   *stamp = 0;
   Handle process(OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION
                                  | PROCESS_QUERY_INFORMATION,
                              FALSE, pid));
   if (!process) return false;
   const std::uintptr_t clientBase = module_base_in(pid, L"RobloxPlayerBeta.exe");
   if (clientBase == 0) return false;
   return pe_identity(process.get(), clientBase, size, stamp);
}

} // namespace prismshade::windows
