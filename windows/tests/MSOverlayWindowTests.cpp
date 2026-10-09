#include "../overlay/MSOverlayWindow.h"

#include <cstdlib>
#include <iostream>

using namespace prismshade::windows;

static void require(bool value, const char *message)
{
   if (!value) {
      std::cerr << message << " (Windows error " << GetLastError() << ")\n";
      std::exit(1);
   }
}

int main()
{
   require(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE,
      "Per-monitor window coordinates unavailable");
   const HINSTANCE instance = GetModuleHandleW(nullptr);
   WNDCLASSW windowClass{};
   windowClass.lpfnWndProc = DefWindowProcW;
   windowClass.hInstance = instance;
   windowClass.lpszClassName = L"PrismShadeWindowControl";
   require(RegisterClassW(&windowClass) != 0, "Control window class unavailable");
   const HWND target = CreateWindowW(windowClass.lpszClassName, L"PrismShade synthetic target",
      WS_OVERLAPPEDWINDOW, 80, 80, 900, 650, nullptr, nullptr, instance, nullptr);
   const HWND overlay = CreateWindowExW(OverlayExtendedStyle, windowClass.lpszClassName,
      L"PrismShade synthetic overlay", OverlayWindowStyle, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr);
   require(target && overlay, "Synthetic windows unavailable");
   ShowWindow(target, SW_SHOWNOACTIVATE);
   require(configure_overlay_window(overlay), "Layered transparent window configuration failed");
   require(!IsWindowVisible(overlay), "Overlay shown before a rendered frame");

   const RECT placements[] = {{80, 80, 980, 730}, {160, 120, 760, 520}, {20, 30, 1200, 800}};
   for (const RECT &placement : placements) {
      require(SetWindowPos(target, nullptr, placement.left, placement.top,
         placement.right - placement.left, placement.bottom - placement.top,
         SWP_NOZORDER | SWP_NOACTIVATE) != FALSE, "Synthetic move/resize failed");
      RECT bounds{};
      require(target_client_bounds(target, bounds), "Target client bounds unavailable");
      require(align_overlay_window(overlay, bounds, true), "Overlay move/resize failed");
      RECT actual{};
      require(GetWindowRect(overlay, &actual) && EqualRect(&actual, &bounds),
         "Overlay does not match the target client area exactly");
      RECT client{};
      require(GetClientRect(overlay, &client) && client.right == bounds.right - bounds.left
         && client.bottom == bounds.bottom - bounds.top, "Overlay includes a border or caption");
      require(process_window(GetCurrentProcessId()) == target, "Overlay selected as the game window");
   }

   const LONG_PTR inputStyles = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
   require((GetWindowLongPtrW(overlay, GWL_EXSTYLE) & inputStyles) == inputStyles,
      "Overlay intercepts input by default");
   require((GetWindowLongPtrW(overlay, GWL_STYLE) & (WS_CAPTION | WS_THICKFRAME)) == 0,
      "Overlay has opaque window chrome");
   require(set_overlay_editing(overlay, true), "ReShade editing input unavailable");
   require((GetWindowLongPtrW(overlay, GWL_EXSTYLE) & (WS_EX_TRANSPARENT | WS_EX_NOACTIVATE)) == 0,
      "Editing mode remains click-through");
   require(set_overlay_editing(overlay, false), "Click-through restoration failed");
   require((GetWindowLongPtrW(overlay, GWL_EXSTYLE) & inputStyles) == inputStyles,
      "Leaving editing mode intercepts game input");

   ShowWindow(target, SW_MINIMIZE);
   RECT bounds{};
   require(!target_client_bounds(target, bounds), "Minimized target exposes drawable bounds");
   ShowWindow(target, SW_RESTORE);
   require(target_client_bounds(target, bounds), "Restored target cannot be followed");
   ShowWindow(target, SW_HIDE);
   require(!target_client_bounds(target, bounds), "Hidden target exposes drawable bounds");
   DestroyWindow(overlay);
   DestroyWindow(target);
   std::cout << "Overlay client bounds, borderless styles and input restoration controls passed\n";
}
