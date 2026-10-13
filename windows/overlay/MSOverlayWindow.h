#pragma once

#include "../platform/MSWin32.h"
#include <cstdint>

namespace prismshade::windows {

constexpr DWORD OverlayWindowStyle = WS_POPUP;
constexpr DWORD OverlayExtendedStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED
   | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;

HWND process_window(DWORD pid);
bool target_client_bounds(HWND target, RECT &bounds);
// The window's visible frame, which is what window capture delivers: DWM's
// extended frame bounds, or the window rectangle where DWM does not answer.
bool target_frame_bounds(HWND target, RECT &bounds);
bool configure_overlay_window(HWND window);
bool set_overlay_editing(HWND window, bool editing);
bool align_overlay_window(HWND window, const RECT &bounds, bool show);

}
