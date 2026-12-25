// Loader bounds and offset round-trip controls.
//
// The PE checks themselves live in MSManualMap.cpp inside an anonymous
// namespace (dumpbin reports them Static), so they cannot be linked directly.
// These controls drive the external routes that reach them:
//
//   * manual_map_disguised - our own header parse, image layout, import
//     resolution and viewSize clamps, run against a disposable child process;
//   * manual_map_section   - the kernel image-section route, as a positive
//     control that the harness maps a real image and refuses a broken one;
//   * load_offsets         - the read side of the offsets.json dump, including
//     the decimal OM slot numbers.
//
// A malformed input must return false and leave the target alive.  A crash or a
// hang is a failure; the process-survival check is what tells them apart.

#include "../loaders/MSManualMap.h"
#include "../loaders/MSDetectionGuard.h"
#include "../loaders/MSOffsetDump.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace pw = prismshade::windows;

namespace prismshade::windows {
bool write_handoff_record(const std::filesystem::path &path, const void *data, std::size_t size);
bool read_handoff_record(const std::filesystem::path &path, std::string &text);
}

namespace {

int failures = 0;

void require(bool condition, const char *what)
{
   if (!condition) {
      std::printf("FAIL %s\n", what);
      ++failures;
   }
}

std::filesystem::path scratch_directory()
{
   const std::filesystem::path path = std::filesystem::temp_directory_path()
      / ("prismshade-loader-bounds-" + std::to_string(GetCurrentProcessId()));
   std::error_code ignored;
   std::filesystem::remove_all(path, ignored);
   std::filesystem::create_directories(path, ignored);
   return path;
}

std::filesystem::path system_module(const wchar_t *name)
{
   wchar_t directory[MAX_PATH]{};
   const UINT got = GetSystemDirectoryW(directory, MAX_PATH);
   if (got == 0 || got >= MAX_PATH) return {};
   return std::filesystem::path(directory) / name;
}

// A child that does nothing but stay alive while the mapper touches it.
HANDLE spawn_holder(DWORD *pid)
{
   wchar_t executable[MAX_PATH]{};
   if (GetModuleFileNameW(nullptr, executable, MAX_PATH) == 0) return nullptr;
   std::wstring command = L"\"" + std::wstring(executable) + L"\" --hold";
   STARTUPINFOW startup{};
   startup.cb = sizeof(startup);
   PROCESS_INFORMATION process{};
   if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
          &startup, &process))
      return nullptr;
   CloseHandle(process.hThread);
   *pid = process.dwProcessId;
   return process.hProcess;
}

// A file image with a real DOS/NT header at 0x80 and one section entry after it.
// Every field a case cares about is overwritten afterwards.
std::vector<std::uint8_t> make_image(std::uint32_t size_of_image, std::uint32_t size_of_headers)
{
   constexpr std::size_t kDosAt = 0x80;
   const std::size_t sections_at = kDosAt + sizeof(IMAGE_NT_HEADERS64);
   std::vector<std::uint8_t> image(sections_at + sizeof(IMAGE_SECTION_HEADER) + 0x200, 0);
   auto *dos = reinterpret_cast<IMAGE_DOS_HEADER *>(image.data());
   dos->e_magic = IMAGE_DOS_SIGNATURE;
   dos->e_lfanew = static_cast<LONG>(kDosAt);
   auto *nt = reinterpret_cast<IMAGE_NT_HEADERS64 *>(image.data() + kDosAt);
   nt->Signature = IMAGE_NT_SIGNATURE;
   nt->FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
   nt->FileHeader.NumberOfSections = 1;
   nt->FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
   nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
   nt->OptionalHeader.ImageBase = 0x180000000;
   nt->OptionalHeader.SectionAlignment = 0x1000;
   nt->OptionalHeader.FileAlignment = 0x200;
   nt->OptionalHeader.AddressOfEntryPoint = 0x1000;
   nt->OptionalHeader.SizeOfImage = size_of_image;
   nt->OptionalHeader.SizeOfHeaders = size_of_headers;
   auto *section = IMAGE_FIRST_SECTION(nt);
   section->VirtualAddress = 0x1000;
   section->Misc.VirtualSize = 0x1000;
   section->Characteristics = IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE;
   return image;
}

IMAGE_NT_HEADERS64 *nt_of(std::vector<std::uint8_t> &image)
{
   const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(image.data());
   return reinterpret_cast<IMAGE_NT_HEADERS64 *>(image.data() + dos->e_lfanew);
}

// One section per (virtual size, characteristics) pair.  Used by the detection
// guard controls: the guard reads only the PE headers and section table.
std::vector<std::uint8_t> make_section_image(std::uint32_t size_of_image,
   std::initializer_list<std::pair<std::uint32_t, std::uint32_t>> sections)
{
   constexpr std::size_t kDosAt = 0x80;
   const std::size_t table_at = kDosAt + sizeof(IMAGE_NT_HEADERS64);
   std::vector<std::uint8_t> image(table_at + sections.size() * sizeof(IMAGE_SECTION_HEADER)
      + 0x200, 0);
   auto *dos = reinterpret_cast<IMAGE_DOS_HEADER *>(image.data());
   dos->e_magic = IMAGE_DOS_SIGNATURE;
   dos->e_lfanew = static_cast<LONG>(kDosAt);
   auto *nt = reinterpret_cast<IMAGE_NT_HEADERS64 *>(image.data() + kDosAt);
   nt->Signature = IMAGE_NT_SIGNATURE;
   nt->FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
   nt->FileHeader.NumberOfSections = static_cast<WORD>(sections.size());
   nt->FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
   nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
   nt->OptionalHeader.ImageBase = 0x180000000;
   nt->OptionalHeader.SectionAlignment = 0x1000;
   nt->OptionalHeader.FileAlignment = 0x200;
   nt->OptionalHeader.AddressOfEntryPoint = 0x1000;
   nt->OptionalHeader.SizeOfImage = size_of_image;
   nt->OptionalHeader.SizeOfHeaders = 0x1000;
   auto *section = IMAGE_FIRST_SECTION(nt);
   std::uint32_t rva = 0x1000;
   for (const auto &entry : sections) {
      section->VirtualAddress = rva;
      section->Misc.VirtualSize = entry.first;
      section->Characteristics = entry.second;
      rva += (entry.first + 0xFFFu) & ~0xFFFu;
      ++section;
   }
   return image;
}

void detection_guard_controls()
{
   using namespace prismshade::windows::detection;
   require(kExitCode == 69, "the detection guard exit code is 69");
   require(std::wstring(kMessage)
         == L"error code 69 - they detected us again <3 please tell the devs to fix it ( sorry blame roblox )",
      "the detection guard message is exact");

   constexpr std::uint32_t kExec = IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE;
   constexpr std::uint32_t kData = IMAGE_SCN_CNT_INITIALIZED_DATA;
   std::uint32_t widest = 0;
   std::uint32_t offender = 0;

   // The split stub shape: two executable sections under the floor, even though
   // their pages are adjacent.  The guard measures each section, not the merged
   // VirtualQueryEx region.
   auto split = make_section_image(0x20000, {{0x8AE8, kExec}, {0x58B4, kExec}});
   require(!image_executable_over_floor(split.data(), split.size(), &widest, &offender),
      "two executable sections under 0xA000 are accepted");
   require(widest == 0x9000, "the widest split section is page-rounded to 0x9000");

   // One section at the floor is the shape Hyperion scans.
   auto over = make_section_image(0x20000, {{0xA000, kExec}});
   require(image_executable_over_floor(over.data(), over.size(), &widest, &offender),
      "an executable section at 0xA000 is refused");
   require(widest == 0xA000 && offender == 0x1000,
      "the over-floor section reports its span and RVA");

   // 0x9F00 rounds up to 0xA000: the page-rounded span is what the guard sees.
   auto edge = make_section_image(0x20000, {{0x9F00, kExec}});
   require(image_executable_over_floor(edge.data(), edge.size(), &widest, &offender),
      "a 0x9F00 executable section rounds to the 0xA000 floor");

   // A large data section is not executable and must not trip the guard.
   auto data = make_section_image(0x40000, {{0x20000, kData}});
   require(!image_executable_over_floor(data.data(), data.size(), &widest, &offender),
      "a large non-executable section is ignored");
}

void write_file(const std::filesystem::path &path, const std::vector<std::uint8_t> &bytes)
{
   std::ofstream stream(path, std::ios::binary | std::ios::trunc);
   stream.write(reinterpret_cast<const char *>(bytes.data()),
      static_cast<std::streamsize>(bytes.size()));
}

bool alive(HANDLE process)
{
   DWORD code = 0;
   return GetExitCodeProcess(process, &code) && code == STILL_ACTIVE;
}

void offsets_round_trip(const std::filesystem::path &directory)
{
   // The exact shape dump_offsets writes: addresses through hex_value(), the two
   // OM slots through std::to_string, i.e. decimal.  Slot 33 read as hex would be
   // 0x33 = 51, so a swap to json_hex changes the value and fails here.
   const std::filesystem::path path = directory / L"offsets.json";
   const std::string text =
      "{\n"
      "  \"format\": 5,\n"
      "  \"client_size\": \"0x0a000000\",\n"
      "  \"client_stamp\": \"0x5f000000\",\n"
      "  \"client_base\": \"0x7ff600000000\",\n"
      "  \"client_dll_size\": \"0x01100000\",\n"
      "  \"client_dll_stamp\": \"0x5e000000\",\n"
      "  \"dxgi_base\": \"0x7ffa00000000\",\n"
      "  \"dxgi_size\": \"0x00100000\",\n"
      "  \"dxgi_stamp\": \"0x11111111\",\n"
      "  \"d3d11_base\": \"0x7ff900000000\",\n"
      "  \"d3d11_size\": \"0x00400000\",\n"
      "  \"d3d11_stamp\": \"0x22222222\",\n"
      "  \"om_anchor_slot\": 53,\n"
      "  \"om_forward_slot\": 33,\n"
      "  \"om_table_object\": \"0x123456789abc\",\n"
      "  \"om_clear_rva\": \"0x000a1b2c\",\n"
      "  \"om_forward_rva\": \"0x000a1a40\",\n"
      "  \"present_rva\": \"0x00002030\",\n"
      "  \"swapchain_object\": \"0x11112222\",\n"
      "  \"wrapper_object\": \"0x33334444\",\n"
      "  \"wrapper_table_rva\": \"0x00055600\",\n"
      "  \"visual_engine_rva\": \"0x008e87878\",\n"
      "  \"visual_engine_view_matrix\": \"0x1b0\"\n"
      "}\n";
   {
      std::ofstream stream(path, std::ios::binary | std::ios::trunc);
      stream.write(text.data(), static_cast<std::streamsize>(text.size()));
   }
   pw::OffsetDump dump{};
   std::wstring error;
   require(pw::load_offsets(path, &dump, &error), "a dump-shaped offsets.json loads");
   require(dump.omAnchorSlot == 53, "the anchor slot loads as decimal 53, not hex 0x53");
   require(dump.omForwardSlot == 33, "the forward slot loads as decimal 33, not hex 0x33");
   require(dump.omClearRva == 0x000a1b2c, "the clear RVA loads as hex");
   require(dump.omForwardRva == 0x000a1a40, "the forward RVA loads as hex");
   require(dump.omTableObject == 0x123456789abcull, "the table object loads as hex");
   require(dump.clientSize == 0x0a000000ull, "the client size loads as hex");
   require(dump.clientTimestamp == 0x5f000000u, "the client stamp loads as hex");
   require(dump.format == 5, "the dump format loads");
   require(dump.clientDllSize == 0x01100000ull, "the client DLL size loads as hex");
   require(dump.clientDllTimestamp == 0x5e000000u, "the client DLL stamp loads as hex");
   require(dump.d3d11Timestamp == 0x22222222u, "the d3d11 stamp loads as hex");
   require(dump.dxgiTimestamp == 0x11111111u, "the dxgi stamp loads as hex");
   require(dump.visualEngineRva == 0x008e87878ull, "the VisualEngine RVA loads as hex");
   require(dump.visualEngineViewMatrix == 0x1b0, "the view-matrix offset loads as hex");
   require(pw::offsets_complete(dump), "a complete format-5 dump is accepted");

   // A dump missing the camera offsets is refused even though it loads.
   const std::filesystem::path noCamera = directory / L"no-camera.json";
   {
      std::ofstream stream(noCamera, std::ios::binary | std::ios::trunc);
      const char body[] =
         "{\n  \"format\": 5,\n  \"client_size\": \"0x01230000\",\n"
         "  \"client_stamp\": \"0x5f000000\",\n  \"client_dll_size\": \"0x01100000\",\n"
         "  \"client_dll_stamp\": \"0x5e000000\",\n  \"dxgi_size\": \"0x100000\",\n"
         "  \"d3d11_size\": \"0x400000\",\n  \"d3d11_stamp\": \"0x22222222\",\n"
         "  \"om_clear_rva\": \"0xa1b2c\",\n  \"om_forward_rva\": \"0xa1a40\"\n}\n";
      stream.write(body, sizeof(body) - 1);
   }
   pw::OffsetDump partial{};
   require(pw::load_offsets(noCamera, &partial, &error), "a partial dump still loads");
   require(!pw::offsets_complete(partial), "a dump without camera offsets is refused");

   // A file with no OM route recorded still loads, and the slot defaults are the
   // SDK's numbers, not zero.
   const std::filesystem::path sparse = directory / L"sparse.json";
   {
      std::ofstream stream(sparse, std::ios::binary | std::ios::trunc);
      const char body[] = "{\n  \"client_size\": \"0x1000\"\n}\n";
      stream.write(body, sizeof(body) - 1);
   }
   pw::OffsetDump defaults{};
   require(pw::load_offsets(sparse, &defaults, &error), "a dump without an OM route still loads");
   require(defaults.omAnchorSlot == 53 && defaults.omForwardSlot == 33,
      "the OM slot defaults are 53 and 33");

   // A truncated or missing identity fails closed instead of loading zeros.
   const std::filesystem::path broken = directory / L"broken.json";
   {
      std::ofstream stream(broken, std::ios::binary | std::ios::trunc);
      const char body[] = "{\n  \"om_forward_slot\": 33\n}\n";
      stream.write(body, sizeof(body) - 1);
   }
   pw::OffsetDump rejected{};
   require(!pw::load_offsets(broken, &rejected, &error), "a dump without a client identity is refused");
}

void malformed_images(const std::filesystem::path &directory, DWORD pid, HANDLE process)
{
   const std::filesystem::path host = system_module(L"d3d11.dll");
   require(!host.empty() && std::filesystem::exists(host), "the host system module is present");

   std::uintptr_t base = 0;
   int case_index = 0;
   const auto refuses = [&](const char *name, const std::vector<std::uint8_t> &image) {
      const std::filesystem::path path = directory / (std::string("case-")
         + std::to_string(case_index++) + ".dll");
      write_file(path, image);
      base = 0;
      const bool mapped = pw::manual_map_disguised(pid, path, host, &base);
      std::printf("case %s: %s\n", name, mapped ? "MAPPED" : "refused");
      require(!mapped, name);
      require(alive(process), "the target survives a refused map");
   };

   // Oversized headers: e_lfanew points past the end of the file.
   {
      std::vector<std::uint8_t> image = make_image(0x2000, 0x2000);
      reinterpret_cast<IMAGE_DOS_HEADER *>(image.data())->e_lfanew =
         static_cast<LONG>(image.size() - 2);
      refuses("oversized headers are refused", image);
   }
   // An image larger than the view the mapper borrowed.
   {
      refuses("an image beyond the view is refused", make_image(0x7FFF0000, 0x2000));
   }
   // A section that reaches past the view.
   {
      std::vector<std::uint8_t> image = make_image(0x2000, 0x2000);
      IMAGE_FIRST_SECTION(nt_of(image))->Misc.VirtualSize = 0xFFFFFFFF;
      refuses("a section beyond the view is refused", image);
   }
   // Cyclic imports: the name thunk table never terminates, and the IAT runs off
   // the image first.  A walk bounded by the image returns false; an unbounded
   // one hangs or faults.
   {
      std::vector<std::uint8_t> image = make_image(0x4000, 0x4000);
      image.resize(0x4000);
      IMAGE_NT_HEADERS64 *nt = nt_of(image);
      // The import bytes live at RVA == file offset, so the section copies them
      // into the laid-out image the resolver walks.
      IMAGE_FIRST_SECTION(nt)->PointerToRawData = 0x1000;
      IMAGE_FIRST_SECTION(nt)->SizeOfRawData = 0x3000;
      nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress = 0x1000;
      nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].Size =
         sizeof(IMAGE_IMPORT_DESCRIPTOR);
      auto *descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(image.data() + 0x1000);
      descriptor->Name = 0x1100;
      std::memcpy(image.data() + 0x1100, "kernel32.dll", sizeof("kernel32.dll"));
      descriptor->OriginalFirstThunk = 0x1200;
      descriptor->FirstThunk = 0x3FF0; // two entries fit, the third runs off the image
      auto *names = reinterpret_cast<std::uint64_t *>(image.data() + 0x1200);
      names[0] = 0x3000;
      names[1] = 0x3000;
      auto *by_name = reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(image.data() + 0x3000);
      by_name->Hint = 0;
      std::memcpy(by_name->Name, "GetLastError", sizeof("GetLastError"));
      refuses("cyclic imports are refused at the image bound", image);
   }

   // Detection guard: an executable section at Hyperion's 0xA000 floor is
   // refused before the image can be scanned, the target stays alive, and the
   // host gets exit code 69 with the exact message.
   {
      constexpr std::uint32_t kExec = IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE;
      const std::filesystem::path path = directory / L"over-floor.dll";
      write_file(path, make_section_image(0x20000, {{0xA000, kExec}}));
      pw::manual_map_clear_detection();
      base = 0;
      const bool mapped = pw::manual_map_disguised(pid, path, host, &base);
      require(!mapped, "an executable section at 0xA000 is refused by the disguised map");
      require(pw::manual_map_detection_triggered(),
         "the disguised map records the detection guard");
      require(pw::manual_map_detection_exit_code() == 69,
         "the detection guard reports exit code 69");
      require(std::wstring(pw::manual_map_detection_message())
            == L"error code 69 - they detected us again <3 please tell the devs to fix it ( sorry blame roblox )",
         "the detection guard reports the exact message");
      require(alive(process), "the target survives a refused over-floor map");

      pw::manual_map_clear_detection();
      require(!pw::manual_map_patch_om(pid, 0x1000, path, 33, false),
         "patchom refuses an over-floor image");
      require(pw::manual_map_detection_triggered(),
         "patchom records the detection guard");

      pw::manual_map_clear_detection();
      require(!pw::manual_map_bringup_section(pid, 0x1000, path),
         "section bring-up refuses an over-floor image");
      require(pw::manual_map_detection_triggered(),
         "section bring-up records the detection guard");
   }

   // Positive control for the guard: the same route accepts an under-floor
   // image, so the refusal above is not a harness that always says no.
   {
      constexpr std::uint32_t kExec = IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE;
      const std::filesystem::path path = directory / L"under-floor.dll";
      write_file(path, make_section_image(0x20000, {{0x9000, kExec}}));
      pw::manual_map_clear_detection();
      base = 0;
      const bool mapped = pw::manual_map_disguised(pid, path, host, &base);
      require(mapped && base != 0, "an executable section under 0xA000 maps");
      require(!pw::manual_map_detection_triggered(),
         "the under-floor map does not trip the detection guard");
      require(alive(process), "the target survives an under-floor map");
   }

   // Positive control: the same child accepts a real image through the kernel
   // section route, so the refusals above are not a harness that always says no.
   wchar_t self[MAX_PATH]{};
   require(GetModuleFileNameW(nullptr, self, MAX_PATH) != 0, "the test executable names itself");
   std::uintptr_t mapped_base = 0;
   const bool mapped = pw::manual_map_section(pid, self, &mapped_base);
   std::printf("positive control: %s base=0x%llx\n", mapped ? "mapped" : "REFUSED",
      static_cast<unsigned long long>(mapped_base));
   require(mapped && mapped_base != 0, "a real image maps into the target");
   require(alive(process), "the target survives a successful map");
}

// The private handoff records are written by one injector command and read by
// the next.  They must round-trip and carry a real DACL, not a NULL one.
void handoff_round_trip(const std::filesystem::path &directory)
{
   const std::filesystem::path path = directory / L"prismshade-section-test.txt";
   const char first[] = "7ffc6a7e0000 1dd909316b01ca6\n";
   const char second[] = "1d2f6870000 1dd908f31319a49\n";
   require(pw::write_handoff_record(path, first, sizeof(first) - 1),
      "a handoff record is created fresh");
   std::string text;
   require(pw::read_handoff_record(path, text) && text == first,
      "the handoff record reads back unchanged");
   // A stale record is removed and replaced, not appended to or refused.
   require(pw::write_handoff_record(path, second, sizeof(second) - 1),
      "an existing handoff record is replaced");
   text.clear();
   require(pw::read_handoff_record(path, text) && text == second,
      "the replaced handoff record reads back the new value");

   using QuerySecurityFn = LONG (NTAPI *)(HANDLE, ULONG, PSECURITY_DESCRIPTOR, ULONG, PULONG);
   const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
   const auto querySecurity = ntdll == nullptr ? nullptr
      : reinterpret_cast<QuerySecurityFn>(GetProcAddress(ntdll, "NtQuerySecurityObject"));
   HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
   require(file != INVALID_HANDLE_VALUE && querySecurity != nullptr,
      "the handoff record opens for a DACL query");
   if (file != INVALID_HANDLE_VALUE && querySecurity != nullptr) {
      std::uint8_t buffer[0x200]{};
      ULONG needed = 0;
      const LONG status = querySecurity(file, 0x4 /* DACL_SECURITY_INFORMATION */,
         reinterpret_cast<PSECURITY_DESCRIPTOR>(buffer), sizeof(buffer), &needed);
      const auto *sd = reinterpret_cast<const SECURITY_DESCRIPTOR_RELATIVE *>(buffer);
      require(status >= 0 && needed > sizeof(SECURITY_DESCRIPTOR_RELATIVE)
             && (sd->Control & SE_DACL_PRESENT) != 0 && sd->Dacl != 0,
         "the handoff record carries a private DACL rather than a NULL one");
      require((sd->Control & SE_DACL_PROTECTED) == 0 || sd->Dacl != 0,
         "the private DACL is present in the descriptor");
   }
   if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
}

} // namespace

int main(int argc, char **argv)
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   if (argc > 1 && std::strcmp(argv[1], "--hold") == 0) {
      Sleep(30000);
      return 0;
   }

   const std::filesystem::path directory = scratch_directory();
   detection_guard_controls();
   offsets_round_trip(directory);
   handoff_round_trip(directory);

   DWORD pid = 0;
   HANDLE process = spawn_holder(&pid);
   require(process != nullptr, "the disposable target starts");
   if (process != nullptr) {
      malformed_images(directory, pid, process);
      TerminateProcess(process, 0);
      WaitForSingleObject(process, 5000);
      CloseHandle(process);
   }

   std::error_code ignored;
   std::filesystem::remove_all(directory, ignored);

   if (failures != 0) {
      std::printf("%d loader bounds failure(s)\n", failures);
      return 1;
   }
   std::printf("Loader bounds and offset controls passed\n");
   return 0;
}
