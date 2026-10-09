#include "MSFixtureShutdown.h"
#include "MSWindowsHost.h"

#include <iostream>
#include <stdexcept>

using namespace prismshade::windows;

static constexpr UINT QueryCloseCount = WM_APP + 1;
static constexpr UINT QuitForeign = WM_APP + 2;

static void require(bool value, const char *message)
{
   if (value) return;
   throw std::runtime_error(std::string(message) + " (Windows error " + std::to_string(GetLastError()) + ")");
}

struct ForeignWindow {
   Handle process;
   HWND window = nullptr;
   ~ForeignWindow() {
      if (!process || WaitForSingleObject(process.get(), 0) == WAIT_OBJECT_0) return;
      if (window) PostMessageW(window, QuitForeign, 0, 0);
      if (WaitForSingleObject(process.get(), 2000) != WAIT_OBJECT_0) {
         TerminateProcess(process.get(), 1);
         WaitForSingleObject(process.get(), 2000);
      }
   }
};

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM key, LPARAM data)
{
   if (message == WM_CLOSE) {
      SetWindowLongPtrW(window, GWLP_USERDATA, GetWindowLongPtrW(window, GWLP_USERDATA) + 1);
      return 0;
   }
   if (message == QueryCloseCount) {
      // Sent queries can overtake posted shutdown messages.
      MSG pending{};
      while (PeekMessageW(&pending, window, WM_CLOSE, WM_CLOSE, PM_REMOVE)) DispatchMessageW(&pending);
      return GetWindowLongPtrW(window, GWLP_USERDATA);
   }
   if (message == QuitForeign) { PostQuitMessage(0); return 0; }
   return DefWindowProcW(window, message, key, data);
}

static HWND make_window(const wchar_t *windowClass, const wchar_t *title)
{
   const HINSTANCE instance = GetModuleHandleW(nullptr);
   WNDCLASSW description{};
   description.lpfnWndProc = window_proc;
   description.hInstance = instance;
   description.lpszClassName = windowClass;
   require(RegisterClassW(&description) != 0, "Window class unavailable");
   const HWND window = CreateWindowW(windowClass, title, WS_OVERLAPPED, 0, 0, 0, 0,
      nullptr, nullptr, instance, nullptr);
   require(window != nullptr, "Fixture window unavailable");
   return window;
}

static void pump_messages()
{
   MSG message{};
   while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
   }
}

int wmain(int count, wchar_t **arguments)
{
   try {
   if (count == 3 && wcscmp(arguments[1], L"--foreign-window") == 0) {
      make_window(ControllerWindowClass, arguments[2]);
      Handle ready(OpenEventW(EVENT_MODIFY_STATE, FALSE, arguments[2]));
      require(ready && SetEvent(ready.get()) != FALSE, "Foreign readiness unavailable");
      MSG message{};
      while (GetMessageW(&message, nullptr, 0, 0) > 0) DispatchMessageW(&message);
      return 0;
   }
   require(count == 1, "Invalid fixture shutdown test mode");
   const HWND status = make_window(ControllerWindowClass, L"PrismShade local shutdown control");
   const HWND unrelated = make_window(L"PrismShadeUnrelatedControl", L"PrismShade unrelated window");
   Handle local(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentProcessId()));
   require(static_cast<bool>(local), "Local process unavailable");

   const auto readyName = L"Local\\PrismShadeForeignShutdown-" + std::to_wstring(GetCurrentProcessId());
   Handle ready(CreateEventW(nullptr, TRUE, FALSE, readyName.c_str()));
   require(static_cast<bool>(ready), "Foreign readiness event unavailable");
   wchar_t executable[32768]{};
   require(GetModuleFileNameW(nullptr, executable, 32768) != 0, "Test executable unavailable");
   std::wstring command = L"\"" + std::wstring(executable) + L"\" --foreign-window \"" + readyName + L"\"";
   STARTUPINFOW startup{};
   startup.cb = sizeof(startup);
   PROCESS_INFORMATION child{};
   require(CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
      nullptr, nullptr, &startup, &child) != FALSE, "Foreign window process did not launch");
   ForeignWindow foreign;
   foreign.process.reset(child.hProcess);
   CloseHandle(child.hThread);
   require(WaitForSingleObject(ready.get(), 5000) == WAIT_OBJECT_0, "Foreign window not ready");
   const HWND foreignWindow = FindWindowW(ControllerWindowClass, readyName.c_str());
   foreign.window = foreignWindow;
   require(foreignWindow != nullptr, "Foreign status window unavailable");

   const auto stopped = request_fixture_shutdown(local.get(), ControllerWindowClass);
   require(stopped.requested && stopped.error == ERROR_SUCCESS && stopped.window == status,
      "Shutdown did not target the owned status window");
   pump_messages();
   require(GetWindowLongPtrW(status, GWLP_USERDATA) == 1, "Owned status window did not receive shutdown");
   require(GetWindowLongPtrW(unrelated, GWLP_USERDATA) == 0, "Unrelated owned window received shutdown");
   DWORD_PTR foreignCloseCount = 1;
   require(SendMessageTimeoutW(foreignWindow, QueryCloseCount, 0, 0, SMTO_ABORTIFHUNG, 2000, &foreignCloseCount) != 0
      && foreignCloseCount == 0, "Another process's status window received shutdown");

   const auto missing = request_fixture_shutdown(local.get(), L"PrismShadeMissingControl");
   require(!missing.requested && missing.error == ERROR_NOT_FOUND, "Missing status window was not reported");
   pump_messages();
   require(GetWindowLongPtrW(unrelated, GWLP_USERDATA) == 0, "Missing status fell back to unrelated windows");
   require(PostMessageW(foreignWindow, QuitForeign, 0, 0) != FALSE, "Foreign cleanup request failed");
   require(WaitForSingleObject(foreign.process.get(), 5000) == WAIT_OBJECT_0, "Foreign cleanup did not complete");
   const auto exited = request_fixture_shutdown(foreign.process.get(), ControllerWindowClass);
   require(!exited.requested && exited.error == ERROR_PROCESS_ABORTED, "Exited process was targeted again");
   DestroyWindow(unrelated);
   DestroyWindow(status);
   std::cout << "Owned status shutdown preserved unrelated and foreign windows.\n";
   return 0;
   } catch (const std::exception &error) {
      std::cerr << error.what() << "\n";
      return 1;
   }
}
