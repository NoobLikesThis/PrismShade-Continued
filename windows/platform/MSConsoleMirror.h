#pragma once

#include "MSWin32.h"

#include <filesystem>
#include <thread>

namespace prismshade::windows {

class ConsoleMirror {
public:
   explicit ConsoleMirror(const std::filesystem::path &path) {
      if (!GetConsoleWindow()) AllocConsole();
      SetConsoleTitleW(L"PrismShade injector - live status (keep open)");
      // HKCU\Console leaves QuickEdit on by default, and a console sitting in
      // selection mode stops scrolling output until a key is pressed, which
      // looks exactly like a hung startup. STD_INPUT_HANDLE is not reliably a
      // console handle (a parent may hand the child redirected stdio), so fall
      // back to CONIN$ and put the outcome in the process log so the state is
      // observable instead of guessed at.
      DWORD mode = 0;
      HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
      Handle consoleInput;
      if (!GetConsoleMode(input, &mode)) {
         consoleInput.reset(CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
         input = consoleInput.get();
      }
      if (GetConsoleMode(input, &mode)) {
         const DWORD wanted = (mode | ENABLE_EXTENDED_FLAGS) & ~ENABLE_QUICK_EDIT_MODE;
         const BOOL applied = SetConsoleMode(input, wanted);
         DWORD after = 0;
         const BOOL observed = GetConsoleMode(input, &after);
         std::fprintf(stderr, "CONSOLE quickedit=%s applied=%d mode=0x%lx->0x%lx\n",
            observed && (after & ENABLE_QUICK_EDIT_MODE) == 0 ? "off" : "on",
            applied ? 1 : 0, mode, after);
      } else {
         std::fprintf(stderr, "CONSOLE input mode unavailable error=%lu\n", GetLastError());
      }
      output_.reset(CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
         nullptr, OPEN_EXISTING, 0, nullptr));
      stopped_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
      file_.reset(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
         nullptr, OPEN_EXISTING, 0, nullptr));
      if (!output_ || !stopped_ || !file_) return;
      worker_ = std::thread([this] {
         while (true) {
            char bytes[4096]{};
            DWORD read = 0;
            if (!ReadFile(file_.get(), bytes, sizeof(bytes), &read, nullptr)) break;
            if (read != 0) {
               wchar_t wide[4096]{};
               const int length = MultiByteToWideChar(CP_UTF8, 0, bytes, static_cast<int>(read), wide, 4096);
               DWORD written = 0;
               if (length > 0) WriteConsoleW(output_.get(), wide, static_cast<DWORD>(length), &written, nullptr);
            } else if (WaitForSingleObject(stopped_.get(), 100) == WAIT_OBJECT_0) break;
         }
      });
   }
   ~ConsoleMirror() {
      if (stopped_) SetEvent(stopped_.get());
      if (worker_.joinable()) worker_.join();
   }
   ConsoleMirror(const ConsoleMirror &) = delete;
   ConsoleMirror &operator=(const ConsoleMirror &) = delete;
   bool active() const { return worker_.joinable(); }

private:
   Handle output_;
   Handle stopped_;
   Handle file_;
   std::thread worker_;
};

inline std::string utf8_path(const std::filesystem::path &path)
{
   const auto wide = path.wstring();
   const int length = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
   std::string text(static_cast<std::size_t>(length), '\0');
   if (length > 0) WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), text.data(), length, nullptr, nullptr);
   return text;
}

}
