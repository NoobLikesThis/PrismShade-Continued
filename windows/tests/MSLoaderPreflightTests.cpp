#include "../loaders/MSLoaderPreflight.h"
#include "../platform/MSCaptureCompatibility.h"

#include <cstdio>
#include <cstdlib>

using namespace prismshade::windows;

static void require(bool value, const char *message)
{
   if (value) return;
   std::fprintf(stderr, "Loader preflight failed: %s\n", message);
   std::exit(1);
}

int main()
{
   constexpr std::uint16_t arm64 = 0xaa64;
   constexpr std::uint16_t x86 = 0x014c;
   require(supports_x64_runtime({true, MachineAmd64, MachineUnknown, arm64}),
      "AMD64 process remains compatible on an ARM64 host");
   require(supports_x64_runtime({false, MachineUnknown, MachineUnknown, MachineAmd64}),
      "older native AMD64 Windows remains compatible");
   require(!supports_x64_runtime({true, arm64, MachineUnknown, arm64}),
      "native ARM64 process rejects an AMD64 runtime");
   require(!supports_x64_runtime({true, x86, x86, MachineAmd64}),
      "32-bit process rejects an AMD64 runtime");
   require(!supports_x64_runtime({true, MachineUnknown, MachineUnknown, MachineAmd64}),
      "successful but unknown process-machine query fails closed");
   require(!supports_x64_runtime({false, MachineUnknown, MachineUnknown, arm64}),
      "ambiguous older ARM64 query fails closed");
   require(!supports_x64_runtime({false, MachineUnknown, x86, MachineAmd64}),
      "older WOW64 query rejects a 32-bit target");
   require(loader_block(true, false, false) == LoaderBlock::DynamicCode,
      "dynamic-code prohibition rejects hook preparation");
   require(loader_block(false, true, false) == LoaderBlock::RestrictedSignatures,
      "Microsoft-only signatures reject this runtime");
   require(loader_block(false, false, true) == LoaderBlock::RestrictedSignatures,
      "Store-only signatures reject this runtime");
   require(loader_block(false, false, false) == LoaderBlock::None,
      "unrestricted process permits ordinary loading");
   constexpr std::uint32_t moduleNotFound = 126;
   constexpr std::uint32_t accessDenied = 5;
   require(retry_module_snapshot(SnapshotErrorBadLength, 0), "a changing target module list is snapshotted again");
   require(retry_module_snapshot(SnapshotErrorPartialCopy, SnapshotRetryLimit - 1), "the last permitted retry is still taken");
   require(!retry_module_snapshot(SnapshotErrorBadLength, SnapshotRetryLimit), "snapshot retries are bounded");
   require(!retry_module_snapshot(moduleNotFound, 0), "a completed lookup with no match is not retried");
   require(!retry_module_snapshot(accessDenied, 0), "an inspection failure is reported at once");
   require(SnapshotRetryLimit * SnapshotRetryDelayMilliseconds == 2000, "snapshot retries wait at most two seconds");
   require(supports_capture_hooks(0x8664), "native AMD64 permits the x64 capture hook backend");
   require(!supports_capture_hooks(0xaa64), "ARM64 native code rejects the x64 capture hook backend");
   require(!supports_capture_hooks(0xffff), "unknown native code rejects the x64 capture hook backend");
   require(roblox_client_process(L"RobloxPlayerBeta.exe", false), "standard client name is selected");
   require(roblox_client_process(L"robloxplayerbeta.EXE", false), "client name comparison ignores case");
   require(roblox_client_process(L"eurotrucks2.exe", true), "renamed client beside its client library is selected");
   require(!roblox_client_process(L"eurotrucks2.exe", false), "overlay or another game with the renamed name is not selected");
   require(!roblox_client_process(L"RobloxPlayerBeta.exe.bak", false), "name comparison is exact");
   require(!roblox_client_process(L"overlay.exe", true), "unrelated name is never selected");
   std::puts("Loader and capture preflight controls passed.");
   return 0;
}
