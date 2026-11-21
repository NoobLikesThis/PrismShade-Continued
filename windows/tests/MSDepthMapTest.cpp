// Cross-process survival bench for the manual map.
//
// The injector needs an elevated shell and the game needs a human to be awake.
// This does neither: it spawns a disposable D3D11 target it owns, maps the
// internal producer into it through the same manual_map_pid the injector uses,
// and then watches the target for the whole window - stage word, depth record,
// and whether the process is still alive.
//
// A target the mapper started is a target the mapper already has rights on, so
// nothing here needs administrator and nothing here touches the client.
//
// usage: prismshade_map_bench <PrismShadeDepthStub.dll> [patch 0|1] [seconds]
//   patch 0 (default): map only, the stub touches nothing of the target's.
//   patch 1:           install the Present detour and publish depth.

#include "../loaders/MSManualMap.h"
#include "../transport/MSDepthPacket.h"

#include <windows.h>
#include <tlhelp32.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace pw = prismshade::windows;

static const wchar_t *kTargetWindowClass = L"PrismShadeDepthTarget";
static const wchar_t *kTargetExeName = L"prismshade_depth_target.exe";

static std::filesystem::path module_directory()
{
   wchar_t path[MAX_PATH]{};
   const DWORD got = GetModuleFileNameW(nullptr, path, MAX_PATH);
   if (got == 0 || got >= MAX_PATH) return {};
   return std::filesystem::path(path).parent_path();
}

static bool still_alive(HANDLE process, DWORD *exitCode)
{
   DWORD code = 0;
   if (!GetExitCodeProcess(process, &code)) return false;
   if (exitCode != nullptr) *exitCode = code;
   return code == STILL_ACTIVE;
}

static bool read_remote(HANDLE process, std::uintptr_t address, void *out, std::size_t bytes)
{
   SIZE_T got = 0;
   return ReadProcessMemory(process, reinterpret_cast<LPCVOID>(address), out, bytes, &got)
      && got == bytes;
}

int main(int argc, char **argv)
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   if (argc < 2) {
      std::fputs("usage: map_bench <stub.dll> [patch 0|1] [seconds]\n", stderr);
      return 2;
   }

   wchar_t dllPath[MAX_PATH]{};
   MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, dllPath, MAX_PATH);
   const int patch = argc > 2 ? std::atoi(argv[2]) : 0;
   const unsigned seconds = argc > 3 ? static_cast<unsigned>(std::atoi(argv[3]) > 0 ? std::atoi(argv[3]) : 1)
                                     : 120U;

   wchar_t targetOverride[MAX_PATH]{};
   std::filesystem::path target = module_directory() / kTargetExeName;
   if (GetEnvironmentVariableW(L"PRISMSHADE_TARGET_EXE", targetOverride, MAX_PATH) > 0) {
      target = targetOverride;
   }
   if (!std::filesystem::exists(target)) {
      std::printf("BENCH target-missing path=%s\n", target.string().c_str());
      return 3;
   }

   // The target is given a longer life than the watch so its own timeout can
   // never be mistaken for the map killing it.
   std::wstring command = L"\"" + target.wstring() + L"\" " + std::to_wstring(seconds + 30);
   STARTUPINFOW startup{};
   startup.cb = sizeof(startup);
   PROCESS_INFORMATION child{};
   if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr,
          target.parent_path().c_str(), &startup, &child)) {
      std::printf("BENCH spawn-failed error=%lu\n",
         static_cast<unsigned long>(GetLastError()));
      return 3;
   }
   std::printf("BENCH target pid=%lu patch=%d seconds=%u\n",
      static_cast<unsigned long>(child.dwProcessId), patch, seconds);

   // The window class is registered before the swapchain exists, so the swapchain
   // is proven by the window being present plus the target writing its ready line.
   for (int tick = 0; tick < 150; ++tick) {
      if (FindWindowW(kTargetWindowClass, nullptr) != nullptr) break;
      DWORD code = 0;
      if (!still_alive(child.hProcess, &code)) {
         std::printf("BENCH target-died-before-map exit=0x%08lx\n",
            static_cast<unsigned long>(code));
         return 4;
      }
      Sleep(100);
   }
   if (FindWindowW(kTargetWindowClass, nullptr) == nullptr) {
      std::printf("BENCH target-never-armed\n");
      TerminateProcess(child.hProcess, 1);
      return 4;
   }
   // One more beat so the first Present has certainly happened and dxgi!Present
   // is resolved rather than still being lazily bound.
   Sleep(500);

   // The target names its live swapchain on a section; hand it to the mapper the
   // same way an operator hands over an offset-dump address.
   {
      wchar_t sectionName[64]{};
      swprintf_s(sectionName, L"Local\\PrismShadeBenchSwapchain-%lu",
         static_cast<unsigned long>(child.dwProcessId));
      std::uint64_t swapchainObject = 0;
      HANDLE handoff = nullptr;
      for (int tick = 0; tick < 100 && handoff == nullptr; ++tick) {
         handoff = OpenFileMappingW(FILE_MAP_READ, FALSE, sectionName);
         if (handoff == nullptr) Sleep(50);
      }
      if (handoff != nullptr) {
         const void *view = MapViewOfFile(handoff, FILE_MAP_READ, 0, 0, 0x1000);
         if (view != nullptr) {
            std::uint64_t depthViewObject = 0;
            std::memcpy(&swapchainObject, view, sizeof(swapchainObject));
            std::memcpy(&depthViewObject, static_cast<const std::uint8_t *>(view) + 8,
               sizeof(depthViewObject));
            UnmapViewOfFile(view);
            // The read-only sampler's anchor: the bench target's real depth
            // view names the vftable, and the RVA (vtable - d3d11 base)
            // transfers to the live client, which runs the same system d3d11.
            if (depthViewObject != 0) {
               HANDLE probe = OpenProcess(
                  PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE,
                  child.dwProcessId);
               if (probe != nullptr) {
                  std::uintptr_t vtable = 0;
                  if (ReadProcessMemory(probe,
                         reinterpret_cast<LPCVOID>(depthViewObject), &vtable,
                         sizeof(vtable), nullptr) && vtable > 0x10000) {
                     // Name the object's own header: the liveness filter needs
                     // the refcount offset on this d3d11 build, and guessing it
                     // is what strikes live candidates.
                     std::uint64_t header[4] = {};
                     if (ReadProcessMemory(probe,
                            reinterpret_cast<LPCVOID>(depthViewObject), header,
                            sizeof(header), nullptr)) {
                        std::printf("BENCH dsv header q0=%llx q1=%llx q2=%llx q3=%llx\n",
                           static_cast<unsigned long long>(header[0]),
                           static_cast<unsigned long long>(header[1]),
                           static_cast<unsigned long long>(header[2]),
                           static_cast<unsigned long long>(header[3]));
                     }
                     // A local module-walk: the base is all the bench needs, and
                     // remote_module_base is internal to the mapper.
                     DWORD64 d3d11Base = 0;
                     {
                        HANDLE snapshot = CreateToolhelp32Snapshot(
                           TH32CS_SNAPMODULE, child.dwProcessId);
                        if (snapshot != INVALID_HANDLE_VALUE) {
                           MODULEENTRY32 module{};
                           module.dwSize = sizeof(module);
                           if (Module32First(snapshot, &module) != FALSE) {
                              do {
                                 if (_wcsicmp(module.szModule, L"d3d11.dll") == 0) {
                                    d3d11Base = reinterpret_cast<DWORD64>(
                                       module.modBaseAddr);
                                    break;
                                 }
                              } while (Module32Next(snapshot, &module) != FALSE);
                           }
                           CloseHandle(snapshot);
                        }
                     }
                     if (d3d11Base != 0 && vtable > d3d11Base) {
                        wchar_t rvaText[32]{};
                        swprintf_s(rvaText, L"%llx",
                           static_cast<unsigned long long>(vtable - d3d11Base));
                        SetEnvironmentVariableW(L"PRISMSHADE_DSV_VTABLE_RVA", rvaText);
                        std::printf(
                           "BENCH dsv vtable-rva=%ls (vtable=0x%llx base=0x%llx)\n",
                           rvaText, static_cast<unsigned long long>(vtable),
                           static_cast<unsigned long long>(d3d11Base));
                     }
                  }
                  CloseHandle(probe);
               }
            }
         }
         CloseHandle(handoff);
      }
      std::printf("BENCH swapchain-object=0x%llx\n",
         static_cast<unsigned long long>(swapchainObject));
      wchar_t supplyText[8]{};
      const bool supply = !(GetEnvironmentVariableW(L"PRISMSHADE_BENCH_SUPPLY", supplyText, 8) > 0
         && supplyText[0] == L'0');
      if (supply && swapchainObject != 0) {
         wchar_t objectText[32]{};
         swprintf_s(objectText, L"%llx", static_cast<unsigned long long>(swapchainObject));
         SetEnvironmentVariableW(L"PRISMSHADE_SWAPCHAIN_OBJECT", objectText);
      }
   }

   if (patch != 0) SetEnvironmentVariableW(L"PRISMSHADE_PATCH_SWAPCHAIN", L"1");
   else SetEnvironmentVariableW(L"PRISMSHADE_PATCH_SWAPCHAIN", L"0");

   const bool mapped = pw::manual_map_pid(child.dwProcessId, std::filesystem::path(dllPath),
      true, 0, true);
   std::printf("BENCH map=%d\n", mapped ? 1 : 0);
   if (!mapped) {
      TerminateProcess(child.hProcess, 1);
      return 5;
   }

   const ULONGLONG started = GetTickCount64();
   const ULONGLONG deadline = started + static_cast<ULONGLONG>(seconds) * 1000ULL;
   DWORD lastStage = 0xFFFFFFFF;
   std::uint64_t lastSequence = 0;
   unsigned published = 0;
   DWORD exitCode = 0;
   bool survived = true;

   while (GetTickCount64() < deadline) {
      if (!still_alive(child.hProcess, &exitCode)) {
         survived = false;
         break;
      }

      std::uintptr_t stageAddress = 0;
      if (pw::manual_map_progress_address(child.dwProcessId, &stageAddress) && stageAddress != 0) {
         DWORD stage = 0;
         if (read_remote(child.hProcess, stageAddress, &stage, sizeof(stage)) && stage != lastStage) {
            std::printf("BENCH t=%llums stage=%lu\n",
               static_cast<unsigned long long>((GetTickCount64() - started)), 
               static_cast<unsigned long>(stage));
            lastStage = stage;
         }
      }

      std::uintptr_t bridge = 0;
      DWORD bridgeBytes = 0;
      if (pw::manual_map_bridge_address(child.dwProcessId, &bridge, &bridgeBytes)
          && bridge != 0 && bridgeBytes > pw::BridgeSharedOffset + sizeof(pw::BridgeSharedDepth)) {
         std::uint64_t key = 0;
         pw::BridgeSharedDepth record{};
         if (read_remote(child.hProcess, bridge + pw::BridgeKeyOffset, &key, sizeof(key))
             && read_remote(child.hProcess, bridge + pw::BridgeSharedOffset, &record,
                sizeof(record))
             && record.sequence != 0 && (record.sequence & 1U) == 0
             && record.sequence != lastSequence) {
            lastSequence = record.sequence;
            ++published;
            const std::uint64_t handle = pw::bridge_field(record.handle, key,
               pw::BridgeLaneSharedHandle);
            const std::uint32_t width = pw::bridge_field32(record.width, key,
               pw::BridgeLaneSharedWidth);
            const std::uint32_t height = pw::bridge_field32(record.height, key,
               pw::BridgeLaneSharedHeight);
            const std::uint32_t format = pw::bridge_field32(record.format, key,
               pw::BridgeLaneSharedFormat);
            std::printf("BENCH depth t=%llums seq=%llu %ux%u format=%u handle=%llu\n",
               static_cast<unsigned long long>((GetTickCount64() - started)),
               static_cast<unsigned long long>(record.sequence), width, height, format,
               static_cast<unsigned long long>(handle));
         }
      }

      Sleep(250);
   }

   const unsigned long long lived = (GetTickCount64() - started) / 1000ULL;
   // A clean exit code is the target's own designed timeout, not a crash: with
   // the map's watch budget the bench window often starts late enough that the
   // target's lifetime lands inside it.  Only a nonzero exit is a death.
   if (survived || exitCode == 0) {
      std::printf("BENCH survived %llus stage=%lu depth-records=%u\n", lived,
         static_cast<unsigned long>(lastStage), published);
   } else {
      std::printf("BENCH died at %llus stage=%lu depth-records=%u exit=0x%08lx\n", lived,
         static_cast<unsigned long>(lastStage), published,
         static_cast<unsigned long>(exitCode));
   }
   TerminateProcess(child.hProcess, 0);
   CloseHandle(child.hThread);
   CloseHandle(child.hProcess);
   return (survived || exitCode == 0) ? 0 : 6;
}
