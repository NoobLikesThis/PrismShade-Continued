#pragma once

#include "../platform/MSWin32.h"
#include <cstdint>

namespace prismshade::windows {

constexpr DWORD OverlayWindowStyle = WS_POPUP;
// Not WS_EX_TOPMOST: the NVIDIA overlay owns that band. The window is owned by the
// game window instead, which the window manager keeps directly above its owner.
constexpr DWORD OverlayExtendedStyle = WS_EX_TOOLWINDOW | WS_EX_LAYERED
   | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;

HWND process_window(DWORD pid);
// The largest main window belonging to any live Roblox client.  Joining a place
// can start a fresh client process, and the old pid's window is then gone: the
// panel used to sit at 0,0,0,0 for the rest of the session instead of following
// the new process.
HWND any_client_window(DWORD *pidOut);
// The largest window owned by this pid, whether or not it is on screen and
// without any name rule.  A client that is still the same process can rebuild
// its window on a mode switch, and the rebuilt one is then not found by either
// process_window (not visible yet) or any_client_window (image renamed).  The
// pid is the strongest available evidence and is what this uses.
HWND window_for_pid_any(DWORD pid);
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
// Adds or removes WS_EX_LAYERED. The D3D12 flip-model bridge strips it (layered
// flip-model presentation flickers/black-frames under DWM) and keeps
// WS_EX_TRANSPARENT | WS_EX_NOACTIVATE with forwarded mouse input; the D3D11
// bitblt fallback restores the layered window.
bool set_overlay_layered(HWND window, bool layered);
bool set_overlay_editing(HWND window, bool editing);
bool align_overlay_window(HWND window, const RECT &bounds, bool show);

}
