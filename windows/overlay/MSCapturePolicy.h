#pragma once

#include <cstddef>
#include <string_view>

// Which capture mechanism the overlay tries, in what order, and where the
// game's client area sits inside a desktop frame. Pure logic, so the tests run
// without Windows.
namespace prismshade::windows {

enum class CaptureMode { Automatic, Window, Desktop };

enum class CaptureBackend { Window, Desktop };

struct CaptureAttempt {
   CaptureBackend backend = CaptureBackend::Window;
   bool borderlessRequired = false;
};

constexpr std::size_t kMaximumCaptureAttempts = 3;

struct ScreenRect {
   long left = 0;
   long top = 0;
   long right = 0;
   long bottom = 0;
};

struct CaptureCrop {
   unsigned left = 0;
   unsigned top = 0;
   unsigned width = 0;
   unsigned height = 0;
};

// Windows 10 version 2004. Before it, excluding a window from capture behaves
// as showing it on a monitor only, so a desktop frame would hold the overlay as
// a black rectangle over the game.
constexpr unsigned long kDesktopCaptureMinimumBuild = 19041;

inline bool desktop_capture_available(unsigned long build)
{
   return build >= kDesktopCaptureMinimumBuild;
}

// The value of PRISMSHADE_CAPTURE. Anything but the two named backends leaves
// the choice to the overlay.
inline CaptureMode capture_mode(std::wstring_view value)
{
   if (value == L"window") return CaptureMode::Window;
   if (value == L"desktop") return CaptureMode::Desktop;
   return CaptureMode::Automatic;
}

// The attempts, in order. Automatic prefers window capture without a border,
// which is what Windows 11 grants. Where Windows refuses to drop the border it
// takes the desktop path, which has none, and keeps window capture with its
// border as the last resort so the overlay still runs.
inline std::size_t capture_attempts(CaptureMode mode, bool borderRefused, CaptureAttempt (&attempts)[kMaximumCaptureAttempts])
{
   if (mode == CaptureMode::Window) {
      attempts[0] = {CaptureBackend::Window, false};
      return 1;
   }

   if (mode == CaptureMode::Desktop) {
      attempts[0] = {CaptureBackend::Desktop, false};
      return 1;
   }

   std::size_t count = 0;

   if (!borderRefused) attempts[count++] = {CaptureBackend::Window, true};

   attempts[count++] = {CaptureBackend::Desktop, false};
   attempts[count++] = {CaptureBackend::Window, false};
   return count;
}

// The client area of the game relative to the monitor whose desktop frame is
// captured. A client area that leaves the monitor is refused rather than
// clipped: the overlay is sized to the whole client area, so a clipped frame
// would be drawn stretched.
inline bool client_inside_monitor(const ScreenRect &client, const ScreenRect &monitor, CaptureCrop &crop)
{
   const bool hasArea = client.right > client.left && client.bottom > client.top;
   const bool insideHorizontally = client.left >= monitor.left && client.right <= monitor.right;
   const bool insideVertically = client.top >= monitor.top && client.bottom <= monitor.bottom;

   if (!hasArea || !insideHorizontally || !insideVertically) return false;

   crop.left = static_cast<unsigned>(client.left - monitor.left);
   crop.top = static_cast<unsigned>(client.top - monitor.top);
   crop.width = static_cast<unsigned>(client.right - client.left);
   crop.height = static_cast<unsigned>(client.bottom - client.top);
   return true;
}

}
