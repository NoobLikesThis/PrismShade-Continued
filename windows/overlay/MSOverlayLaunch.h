#pragma once

#include <cstdint>
#include <limits>
#include <string_view>

namespace prismshade::windows {

enum class OverlayMode { Manual, ManualCheck, Setup, Attach, Check, CaptureCheck, Invalid };

struct OverlayLaunch {
   OverlayMode mode = OverlayMode::Invalid;
   std::uint32_t pid = 0;
};

inline OverlayLaunch overlay_launch(int count, const wchar_t *const *arguments)
{
   if (count == 1) return {OverlayMode::Manual, 0};
   if (count == 2 && std::wstring_view(arguments[1]) == L"--setup") return {OverlayMode::Setup, 0};
   if (count == 2 && std::wstring_view(arguments[1]) == L"--manual-check") return {OverlayMode::ManualCheck, 0};
   if (count == 2 && std::wstring_view(arguments[1]) == L"--capture-check") return {OverlayMode::CaptureCheck, 0};
   if (count != 3) return {};

   const std::wstring_view action(arguments[1]);
   const OverlayMode mode = action == L"--pid" ? OverlayMode::Attach
      : action == L"--check" ? OverlayMode::Check : OverlayMode::Invalid;
   if (mode == OverlayMode::Invalid) return {};

   std::uint32_t pid = 0;
   const std::wstring_view number(arguments[2]);
   if (number.empty()) return {};
   for (const wchar_t digit : number) {
      if (digit < L'0' || digit > L'9') return {};
      const auto value = static_cast<std::uint32_t>(digit - L'0');
      if (pid > (std::numeric_limits<std::uint32_t>::max() - value) / 10) return {};
      pid = pid * 10 + value;
   }
   return pid == 0 ? OverlayLaunch{} : OverlayLaunch{mode, pid};
}

}
