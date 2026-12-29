#include "MSOverlayWindow.h"

#include <filesystem>
#include <string>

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

HWND window_for_pid_any(DWORD pid)
{
   struct Search { DWORD pid; unsigned long long area; HWND window; } search{pid, 0, nullptr};
   EnumWindows([](HWND window, LPARAM data) -> BOOL {
      auto *search = reinterpret_cast<Search *>(data);
      DWORD owner = 0;
      GetWindowThreadProcessId(window, &owner);
      if (owner != search->pid || GetWindow(window, GW_OWNER) != nullptr) return TRUE;
      if ((GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0) return TRUE;
      RECT client{};
      if (!GetClientRect(window, &client)) return TRUE;
      if (client.right - client.left < 32 || client.bottom - client.top < 32) return TRUE;
      const auto area = static_cast<std::uint64_t>(client.right) * static_cast<std::uint64_t>(client.bottom);
      if (area > search->area) {
         search->area = area;
         search->window = window;
      }
      return TRUE;
   }, reinterpret_cast<LPARAM>(&search));
   return search.window;
}

HWND any_client_window(DWORD *pidOut)
{
   struct Search { DWORD pid; unsigned long long area; HWND window; } search{0, 0, nullptr};
   EnumWindows([](HWND window, LPARAM data) -> BOOL {
      auto *search = reinterpret_cast<Search *>(data);
      if (!IsWindowVisible(window) || GetWindow(window, GW_OWNER) != nullptr) return TRUE;
      if ((GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0) return TRUE;
      DWORD owner = 0;
      GetWindowThreadProcessId(window, &owner);
      if (owner == 0 || owner == GetCurrentProcessId()) return TRUE;
      HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, owner);
      if (process == nullptr) return TRUE;
      wchar_t path[512]{};
      DWORD size = static_cast<DWORD>(std::size(path));
      const BOOL named = QueryFullProcessImageNameW(process, 0, path, &size);
      CloseHandle(process);
      if (!named) return TRUE;
      std::wstring image(path);
      const auto slash = image.find_last_of(L"\\/");
      const std::wstring folder = slash != std::wstring::npos ? image.substr(0, slash) : std::wstring();
      if (slash != std::wstring::npos) image.erase(0, slash + 1);
      // Named or renamed client.  Matching only "RobloxPlayerBeta.exe" missed the
      // install in Downloads\WEAO-LIVE-..., which is why the retarget never fired
      // and the panel sat at bounds 0,0,0,0 while the game was still running.  The
      // controller already accepts a renamed image by the library beside it; this
      // applies the same rule.
      bool isClient = _wcsicmp(image.c_str(), L"RobloxPlayerBeta.exe") == 0;
      if (!isClient && !folder.empty()) {
         std::error_code ec;
         isClient = std::filesystem::exists(
            std::filesystem::path(folder) / L"RobloxPlayerBeta.dll", ec);
      }
      if (!isClient) return TRUE;
      RECT client{};
      if (!GetClientRect(window, &client) || client.right <= 0 || client.bottom <= 0) return TRUE;
      const auto area = static_cast<unsigned long long>(client.right)
         * static_cast<unsigned long long>(client.bottom);
      if (area > search->area) {
         search->area = area;
         search->window = window;
         search->pid = owner;
      }
      return TRUE;
   }, reinterpret_cast<LPARAM>(&search));
   if (pidOut != nullptr) *pidOut = search.pid;
   return search.window;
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
   // The D3D12 flip-model bridge runs non-layered (flip output and layered
   // attributes do not compose cleanly); nothing to configure there.
   if ((GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_LAYERED) == 0) return true;
   // Opaque, with no frame extended into the client area: each draw covers the
   // whole game frame, and the effects PrismShade runs over it do not keep the
   // alpha channel at one (a pass returning three components leaves it
   // undefined). A window whose per-pixel alpha DWM honored would mix the
   // live game, a frame ahead, under the shaded frame as a ghost.
   return SetLayeredWindowAttributes(window, 0, 255, LWA_ALPHA) != FALSE;
}

bool set_overlay_layered(HWND window, bool layered)
{
   if (window == nullptr) return false;
   LONG_PTR style = GetWindowLongPtrW(window, GWL_EXSTYLE);
   const bool present = (style & WS_EX_LAYERED) != 0;
   if (present != layered) {
      style = layered ? (style | WS_EX_LAYERED)
                      : (style & ~static_cast<LONG_PTR>(WS_EX_LAYERED));
      SetLastError(ERROR_SUCCESS);
      if (SetWindowLongPtrW(window, GWL_EXSTYLE, style) == 0 && GetLastError() != ERROR_SUCCESS) return false;
      if (!SetWindowPos(window, nullptr, 0, 0, 0, 0,
             SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED)) return false;
   }
   return !layered || SetLayeredWindowAttributes(window, 0, 255, LWA_ALPHA) != FALSE;
}

bool set_overlay_editing(HWND window, bool editing)
{
   LONG_PTR style = GetWindowLongPtrW(window, GWL_EXSTYLE);
   const auto inputStyles = static_cast<LONG_PTR>(WS_EX_TRANSPARENT | WS_EX_NOACTIVATE);
   if (editing) style &= ~inputStyles;
   else style |= inputStyles;
   SetLastError(ERROR_SUCCESS);
   if (SetWindowLongPtrW(window, GWL_EXSTYLE, style) == 0 && GetLastError() != ERROR_SUCCESS) return false;
   return SetWindowPos(window, nullptr, 0, 0, 0, 0,
      SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOZORDER) != FALSE;
}

bool align_overlay_window(HWND window, const RECT &bounds, bool show)
{
   const LONG width = bounds.right - bounds.left;
   const LONG height = bounds.bottom - bounds.top;
   if (width <= 0 || height <= 0) return false;
   RECT previous{};
   const bool sameBounds = GetWindowRect(window, &previous) && EqualRect(&previous, &bounds);
   // Raise only when the window is coming back from hidden; re-topping every pass
   // is what made the layered window flicker. An owned window stays above its
   // owner without any z-order call.
   const bool raise = show && !IsWindowVisible(window);
   UINT flags = SWP_NOACTIVATE;
   if (sameBounds) flags |= SWP_NOMOVE | SWP_NOSIZE;
   if (show) flags |= SWP_SHOWWINDOW;
   if (!raise) flags |= SWP_NOZORDER;
   // Topmost, not merely top: a window that another window covers is composed
   // only occasionally by DWM, and its presents are throttled with it.
   return SetWindowPos(window, raise ? HWND_TOP : nullptr, bounds.left, bounds.top,
      width, height, flags) != FALSE;
}

}
