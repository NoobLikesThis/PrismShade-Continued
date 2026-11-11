#pragma once

#include "../platform/MSWin32.h"
#include <cstdint>

namespace prismshade::windows {

constexpr DWORD OverlayWindowStyle = WS_POPUP;
constexpr DWORD OverlayExtendedStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED
   | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;

HWND process_window(DWORD pid);
// The largest main window belonging to any live Roblox client.  Joining a place
// can start a fresh client process, and the old pid's window is then gone: the
// panel used to sit at 0,0,0,0 for the rest of the session instead of following
// the new process.
HWND any_client_window(DWORD *pidOut);
bool target_client_bounds(HWND target, RECT &bounds);
// The window's visible frame, which is what window capture delivers: DWM's
// extended frame bounds, or the window rectangle where DWM does not answer.
bool target_frame_bounds(HWND target, RECT &bounds);

// Whether a window is one the person can actually see. Windows 11 keeps
// SearchHost.exe and other UWP hosts prelaunched as cloaked CoreWindows that
// take the foreground for a moment without ever appearing; an overlay that
// treats one as another app hides itself mid-game.
bool window_shown_to_user(HWND window);
bool configure_overlay_window(HWND window);
bool set_overlay_editing(HWND window, bool editing);
bool align_overlay_window(HWND window, const RECT &bounds, bool show);

}
