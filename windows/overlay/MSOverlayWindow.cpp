#include "MSOverlayWindow.h"

#include <dwmapi.h>

namespace prismshade::windows {

struct WindowSearch {
   DWORD pid;
   HWND selected = nullptr;
   std::uint64_t area = 0;
};

static bool game_window(HWND window, DWORD pid)
{
   DWORD process = 0;
   GetWindowThreadProcessId(window, &process);
   const bool processMatches = process == pid;
   const bool mainWindow = IsWindowVisible(window) && GetWindow(window, GW_OWNER) == nullptr
      && (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) == 0;
   return processMatches && mainWindow;
}

static BOOL CALLBACK find_window(HWND window, LPARAM data)
{
   auto &search = *reinterpret_cast<WindowSearch *>(data);
   if (!game_window(window, search.pid)) return TRUE;
   RECT client{};
   if (!GetClientRect(window, &client) || client.right <= 0 || client.bottom <= 0) return TRUE;
   const auto area = static_cast<std::uint64_t>(client.right) * static_cast<std::uint64_t>(client.bottom);
   if (area > search.area) {
      search.area = area;
      search.selected = window;
   }
   return TRUE;
}

HWND process_window(DWORD pid)
{
   const HWND foreground = GetAncestor(GetForegroundWindow(), GA_ROOT);
   if (foreground && game_window(foreground, pid)) return foreground;
   WindowSearch search{pid};
   EnumWindows(find_window, reinterpret_cast<LPARAM>(&search));
   return search.selected;
}

bool target_client_bounds(HWND target, RECT &bounds)
{
   bounds = {};
   if (!target || !IsWindowVisible(target) || IsIconic(target)) return false;
   RECT client{};
   if (!GetClientRect(target, &client) || client.right <= 0 || client.bottom <= 0) return false;
   POINT corners[] = {{client.left, client.top}, {client.right, client.bottom}};
   if (!ClientToScreen(target, &corners[0]) || !ClientToScreen(target, &corners[1])) return false;
   bounds = {corners[0].x, corners[0].y, corners[1].x, corners[1].y};
   return bounds.right > bounds.left && bounds.bottom > bounds.top;
}

bool target_frame_bounds(HWND target, RECT &bounds)
{
   bounds = {};
   if (!target || !IsWindow(target)) return false;
   const HRESULT asked = DwmGetWindowAttribute(target, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds));
   const bool answered = SUCCEEDED(asked) && bounds.right > bounds.left && bounds.bottom > bounds.top;
   if (answered) return true;
   return GetWindowRect(target, &bounds) != FALSE && bounds.right > bounds.left && bounds.bottom > bounds.top;
}

bool window_shown_to_user(HWND window)
{
   if (!window || !IsWindowVisible(window) || IsIconic(window)) return false;
   int cloaked = 0;
   const HRESULT asked = DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
   const bool hidden_by_composition = SUCCEEDED(asked) && cloaked != 0;
   if (hidden_by_composition) return false;
   RECT bounds{};
   const bool measured = GetWindowRect(window, &bounds) != FALSE;
   return measured && bounds.right > bounds.left && bounds.bottom > bounds.top;
}

bool configure_overlay_window(HWND window)
{
   // Opaque, with no frame extended into the client area: each draw covers the
   // whole game frame, and the effects ReShade runs over it do not keep the
   // alpha channel at one (a pass returning three components leaves it
   // undefined). A window whose per-pixel alpha DWM honored would mix the
   // live game, a frame ahead, under the shaded frame as a ghost.
   return SetLayeredWindowAttributes(window, 0, 255, LWA_ALPHA) != FALSE;
}

bool set_overlay_editing(HWND window, bool editing)
{
   LONG_PTR style = GetWindowLongPtrW(window, GWL_EXSTYLE);
   const auto inputStyles = static_cast<LONG_PTR>(WS_EX_TRANSPARENT | WS_EX_NOACTIVATE);
   if (editing) style &= ~inputStyles;
   else style |= inputStyles;
   SetLastError(ERROR_SUCCESS);
   if (SetWindowLongPtrW(window, GWL_EXSTYLE, style) == 0 && GetLastError() != ERROR_SUCCESS) return false;
   return SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0,
      SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_NOACTIVATE) != FALSE;
}

bool align_overlay_window(HWND window, const RECT &bounds, bool show)
{
   const LONG width = bounds.right - bounds.left;
   const LONG height = bounds.bottom - bounds.top;
   if (width <= 0 || height <= 0) return false;
   RECT previous{};
   const bool sameBounds = GetWindowRect(window, &previous) && EqualRect(&previous, &bounds);
   UINT flags = SWP_NOACTIVATE;
   if (sameBounds) flags |= SWP_NOMOVE | SWP_NOSIZE;
   if (show) flags |= SWP_SHOWWINDOW;
   return SetWindowPos(window, HWND_TOPMOST, bounds.left, bounds.top, width, height, flags) != FALSE;
}

}
