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
      DWORD mode = 0;
      const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
      if (GetConsoleMode(input, &mode)) SetConsoleMode(input, (mode | ENABLE_EXTENDED_FLAGS) & ~ENABLE_QUICK_EDIT_MODE);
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
