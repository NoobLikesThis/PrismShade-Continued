#pragma once

#include <cstdint>
#include <cwctype>

namespace prismshade::windows {

inline constexpr std::uint16_t MachineUnknown = 0;
inline constexpr std::uint16_t MachineAmd64 = 0x8664;

struct ProcessArchitecture {
   bool machineQuerySucceeded = false;
   std::uint16_t processMachine = MachineUnknown;
   std::uint16_t wowMachine = MachineUnknown;
   std::uint16_t nativeMachine = MachineUnknown;
};

inline bool supports_x64_runtime(const ProcessArchitecture &architecture)
{
   if (architecture.machineQuerySucceeded) return architecture.processMachine == MachineAmd64;
   return architecture.wowMachine == MachineUnknown && architecture.nativeMachine == MachineAmd64;
}

enum class LoaderBlock {
   None,
   DynamicCode,
   RestrictedSignatures
};

inline LoaderBlock loader_block(bool dynamicCodeProhibited, bool microsoftSignedOnly, bool storeSignedOnly)
{
   if (dynamicCodeProhibited) return LoaderBlock::DynamicCode;
   const bool restrictedSignatures = microsoftSignedOnly || storeSignedOnly;
   if (restrictedSignatures) return LoaderBlock::RestrictedSignatures;
   return LoaderBlock::None;
}

// A module snapshot of the target fails with these while another thread in the
// target is changing its loader list, which a graphics driver loading its
// user-mode modules does for a while after device creation. Windows documents
// retrying the snapshot until it succeeds; every other error is a real
// inspection failure and is reported at once.
inline constexpr std::uint32_t SnapshotErrorBadLength = 24;
inline constexpr std::uint32_t SnapshotErrorPartialCopy = 299;
inline constexpr unsigned SnapshotRetryDelayMilliseconds = 10;
inline constexpr unsigned SnapshotRetryLimit = 200;

inline bool retry_module_snapshot(std::uint32_t error, unsigned retries)
{
   const bool listChanging = error == SnapshotErrorBadLength || error == SnapshotErrorPartialCopy;
   return listChanging && retries < SnapshotRetryLimit;
}

inline bool same_name_ignoring_case(const wchar_t *left, const wchar_t *right)
{
   for (; *left != L'\0' && *right != L'\0'; ++left, ++right) {
      if (std::towlower(*left) != std::towlower(*right)) return false;
   }
   return *left == *right;
}

inline bool standard_client_name(const wchar_t *name)
{
   return same_name_ignoring_case(name, L"RobloxPlayerBeta.exe");
}

inline bool renamed_client_name(const wchar_t *name)
{
   return same_name_ignoring_case(name, L"eurotrucks2.exe");
}

inline bool roblox_client_process(const wchar_t *name, bool clientLibraryBesideExecutable)
{
   if (standard_client_name(name)) return true;
   const bool renamedClient = renamed_client_name(name);
   return renamedClient && clientLibraryBesideExecutable;
}

}
