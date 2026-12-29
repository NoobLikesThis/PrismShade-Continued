// PrismShade-LogView: opens a .plog written by this build and shows the text.
//
// The key is compiled in, one per build, so the viewer that ships beside an
// installer reads exactly the logs that installer's controller wrote. A .plog
// from another build is refused rather than shown as noise.
#include "../platform/MSLogCrypto.h"

#include <windows.h>
#include <commdlg.h>
#include <string>
#include <fstream>

#pragma comment(lib, "comdlg32.lib")

namespace {

HWND gText = nullptr;
std::string gPlain;

void show_text(const std::string &text)
{
   // Edit controls want CRLF.
   std::string crlf;
   crlf.reserve(text.size() + text.size() / 16);
   for (char character : text) {
      if (character == '\n') crlf += '\r';
      crlf += character;
   }
   SetWindowTextA(gText, crlf.c_str());
}

std::wstring open_dialog(HWND owner)
{
   wchar_t file[MAX_PATH]{};
   OPENFILENAMEW ofn{};
   ofn.lStructSize = sizeof(ofn);
   ofn.hwndOwner = owner;
   ofn.lpstrFilter = L"PrismShade logs (*.plog)\0*.plog\0All files (*.*)\0*.*\0";
   ofn.lpstrFile = file;
   ofn.nMaxFile = MAX_PATH;
   ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
   ofn.lpstrTitle = L"Open a PrismShade log";
   return GetOpenFileNameW(&ofn) ? std::wstring(file) : std::wstring();
}

std::wstring save_dialog(HWND owner)
{
   wchar_t file[MAX_PATH]{};
   OPENFILENAMEW ofn{};
   ofn.lStructSize = sizeof(ofn);
   ofn.hwndOwner = owner;
   ofn.lpstrFilter = L"Text (*.txt)\0*.txt\0All files (*.*)\0*.*\0";
   ofn.lpstrFile = file;
   ofn.nMaxFile = MAX_PATH;
   ofn.lpstrDefExt = L"txt";
   ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
   ofn.lpstrTitle = L"Save the readable log";
   return GetSaveFileNameW(&ofn) ? std::wstring(file) : std::wstring();
}

void load(HWND window)
{
   const std::wstring path = open_dialog(window);
   if (path.empty()) return;

   std::string text;
   if (!prismshade::logging::decrypt_file(path, text)) {
      MessageBoxW(window, L"This log was not written by this build, or the file is damaged.",
         L"PrismShade LogView", MB_OK | MB_ICONWARNING);
      return;
   }
   gPlain = std::move(text);
   show_text(gPlain);
}

void save(HWND window)
{
   if (gPlain.empty()) return;
   const std::wstring path = save_dialog(window);
   if (path.empty()) return;
   HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
      FILE_ATTRIBUTE_NORMAL, nullptr);
   if (file == INVALID_HANDLE_VALUE) {
      MessageBoxW(window, L"Could not open the file for writing.", L"PrismShade LogView", MB_OK | MB_ICONWARNING);
      return;
   }
   const char *data = gPlain.data();
   std::size_t remaining = gPlain.size();
   bool wrote = true;
   while (remaining != 0) {
      const DWORD chunk = static_cast<DWORD>(remaining > 0x10000000u ? 0x10000000u : remaining);
      DWORD written = 0;
      if (!WriteFile(file, data, chunk, &written, nullptr) || written == 0) {
         wrote = false;
         break;
      }
      data += written;
      remaining -= written;
   }
   CloseHandle(file);
   if (!wrote) {
      MessageBoxW(window, L"The log was not fully saved.", L"PrismShade LogView", MB_OK | MB_ICONWARNING);
   }
}

LRESULT CALLBACK proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
   switch (message) {
      case WM_CREATE: {
         gText = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
            8, 44, 780, 480, window, nullptr, nullptr, nullptr);
         SendMessageW(gText, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(ANSI_FIXED_FONT)), TRUE);
         CreateWindowW(L"BUTTON", L"Open log...", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            8, 8, 110, 28, window, reinterpret_cast<HMENU>(1), nullptr, nullptr);
         CreateWindowW(L"BUTTON", L"Save as text...", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            126, 8, 130, 28, window, reinterpret_cast<HMENU>(2), nullptr, nullptr);
         return 0;
      }
      case WM_SIZE: {
         const int width = LOWORD(lparam);
         const int height = HIWORD(lparam);
         if (gText != nullptr && width > 16 && height > 52) {
            MoveWindow(gText, 8, 44, width - 16, height - 52, TRUE);
         }
         return 0;
      }
      case WM_COMMAND:
         if (LOWORD(wparam) == 1) load(window);
         if (LOWORD(wparam) == 2) save(window);
         return 0;
      case WM_DESTROY:
         PostQuitMessage(0);
         return 0;
      default:
         break;
   }
   return DefWindowProcW(window, message, wparam, lparam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, wchar_t *, int)
{
   if (!prismshade::logging::available()) {
      MessageBoxW(nullptr, L"This viewer was built without a log key.", L"PrismShade LogView",
         MB_OK | MB_ICONERROR);
      return 1;
   }

   // --decrypt <in.plog> <out.txt>: the same reader without a window, for support
   // and for checking that a sealed file really is ciphertext.
   int arguments = 0;
   LPWSTR *command = CommandLineToArgvW(GetCommandLineW(), &arguments);
   if (command != nullptr && arguments >= 4 && _wcsicmp(command[1], L"--decrypt") == 0) {
      std::string text;
      const bool ok = prismshade::logging::decrypt_file(command[2], text);
      if (ok) {
         std::ofstream out(command[3], std::ios::binary | std::ios::trunc);
         if (out) out.write(text.data(), static_cast<std::streamsize>(text.size()));
         if (!out) {
            LocalFree(command);
            return 2;
         }
      }
      LocalFree(command);
      return ok ? 0 : 2;
   }
   if (command != nullptr) LocalFree(command);

   WNDCLASSW windowClass{};
   windowClass.lpfnWndProc = proc;
   windowClass.hInstance = instance;
   windowClass.lpszClassName = L"PrismShadeLogView";
   windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
   windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
   RegisterClassW(&windowClass);

   HWND window = CreateWindowExW(0, L"PrismShadeLogView", L"PrismShade LogView",
      WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT, 820, 560,
      nullptr, nullptr, instance, nullptr);
   if (window == nullptr) return 1;

   MSG message{};
   while (GetMessageW(&message, nullptr, 0, 0) > 0) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
   }
   return 0;
}
