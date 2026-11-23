#include "../transport/MSDepthPacket.h"
#include "../transport/MSWindowsPipe.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

using namespace prismshade::windows;

static Handle stopped;
static std::mutex imageLock;
static std::vector<float> depths;
static DepthHeader newest{};
static bool connected = false;
static bool invert = false;
static bool enhanced = false;
static std::atomic<bool> controlPassed{false};
static std::atomic<bool> controlFailed{false};
static FILE *logFile = nullptr;

static void receive(DWORD process, bool check)
{
   const std::wstring name = depth_pipe(process);
   const ULONGLONG deadline = GetTickCount64() + 15000;
   std::vector<float> pixels;
   bool validControl = false;
   while (WaitForSingleObject(stopped.get(), 0) != WAIT_OBJECT_0) {
      Handle pipe(CreateFileW(name.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
      if (!pipe) {
         if (check && GetTickCount64() >= deadline) break;
         WaitForSingleObject(stopped.get(), 100);
         continue;
      }
      std::uint64_t lastFrame = 0;
      bool first = true;
      while (WaitForSingleObject(stopped.get(), 0) != WAIT_OBJECT_0) {
         DepthPacket packet{};
         if (!pipe_transfer(pipe.get(), packet.data(), static_cast<DWORD>(packet.size()), false, stopped.get(), 1500)) break;
         DepthHeader header{};
         if (!decode_depth(packet, header) || header.process != process) break;
         const DWORD size = depth_payload_bytes(header);
         pixels.resize(size / sizeof(float));
         if (size != 0 && !pipe_transfer(pipe.get(), pixels.data(), size, false, stopped.get(), 1500)) break;
         const ULONGLONG now = GetTickCount64();
         const bool ordered = first || header.frame > lastFrame;
         const bool fresh = now >= header.capturedMilliseconds && now - header.capturedMilliseconds <= 1000;
         if (!ordered || !fresh) continue;
         first = false;
         lastFrame = header.frame;
         if (logFile) {
            std::fprintf(logFile, "FRAME pid=%lu frame=%llu size=%ux%u samples=%u status=%u vertices=%llu age=%llu\n",
               process, static_cast<unsigned long long>(header.frame), header.width, header.height, header.samples,
               static_cast<unsigned int>(header.reason), static_cast<unsigned long long>(header.drawVertices),
               static_cast<unsigned long long>(now - header.capturedMilliseconds));
            std::fflush(logFile);
         }
         if (check) {
            if (header.reason == DepthReason::Candidate && header.width == 640 && header.height == 360) {
               const float left = pixels[180U * 640U + 160U];
               const float right = pixels[180U * 640U + 480U];
               validControl = std::fabs(left - 0.2F) < 0.005F && std::fabs(right - 0.8F) < 0.005F;
               if (!validControl) break;
               std::puts("DEPTH positive control: left=0.2 right=0.8");
            }
            if (validControl && header.reason == DepthReason::NoCandidate) {
               std::puts("DEPTH negative control: no candidate after depth draw removed");
               controlPassed = true;
               return;
            }
            if (now >= deadline) break;
         }
         {
            std::lock_guard<std::mutex> guard(imageLock);
            newest = header;
            pixels.swap(depths);
            connected = true;
         }
      }
      {
         std::lock_guard<std::mutex> guard(imageLock);
         connected = false;
         depths.clear();
      }
      if (check) break;
   }
   if (check) controlFailed = true;
}

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM key, LPARAM data)
{
   if (message == WM_DESTROY) {
      SetEvent(stopped.get());
      PostQuitMessage(0);
      return 0;
   }
   if (message == WM_KEYDOWN) {
      if (key == 'I') invert = !invert;
      if (key == 'G') enhanced = !enhanced;
      if (key == VK_ESCAPE) DestroyWindow(window);
      InvalidateRect(window, nullptr, FALSE);
      return 0;
   }
   if (message == WM_TIMER) {
      InvalidateRect(window, nullptr, FALSE);
      return 0;
   }
   if (message == WM_PAINT) {
      PAINTSTRUCT paint{};
      HDC dc = BeginPaint(window, &paint);
      RECT rect{};
      GetClientRect(window, &rect);
      FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
      SetTextColor(dc, RGB(230, 230, 230));
      SetBkMode(dc, TRANSPARENT);
      std::lock_guard<std::mutex> guard(imageLock);
      const ULONGLONG now = GetTickCount64();
      const bool fresh = connected && now >= newest.capturedMilliseconds
         && now - newest.capturedMilliseconds <= 1000;
      char status[256]{};
      std::snprintf(status, sizeof(status), "%s | %ux%u | frame %llu | I: invert | G: display gain | Esc: close",
         fresh ? depth_reason(newest.reason) : "Waiting for current depth (disconnected or stale)",
         newest.width, newest.height, static_cast<unsigned long long>(newest.frame));
      TextOutA(dc, 12, 12, status, static_cast<int>(std::strlen(status)));
      const bool drawable = fresh && newest.reason == DepthReason::Candidate
         && depths.size() == static_cast<std::size_t>(newest.width) * newest.height;
      if (drawable) {
         static std::vector<std::uint32_t> image;
         image.resize(depths.size());
         for (std::size_t i = 0; i < depths.size(); ++i) {
            const float raw = depths[i];
            const float gain = enhanced && std::isfinite(raw) ? std::pow(std::clamp(raw, 0.0F, 1.0F), 0.125F) : raw;
            const std::uint32_t gray = depth_to_gray(gain, invert);
            image[i] = gray | (gray << 8) | (gray << 16);
         }
         BITMAPINFO bitmap{};
         bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
         bitmap.bmiHeader.biWidth = static_cast<LONG>(newest.width);
         bitmap.bmiHeader.biHeight = -static_cast<LONG>(newest.height);
         bitmap.bmiHeader.biPlanes = 1;
         bitmap.bmiHeader.biBitCount = 32;
         bitmap.bmiHeader.biCompression = BI_RGB;
         StretchDIBits(dc, 0, 42, rect.right, std::max(1L, rect.bottom - 42), 0, 0,
            static_cast<int>(newest.width), static_cast<int>(newest.height), image.data(), &bitmap, DIB_RGB_COLORS, SRCCOPY);
      }
      EndPaint(window, &paint);
      return 0;
   }
   return DefWindowProcW(window, message, key, data);
}

int prismshade_depthview_main(int count, wchar_t **arguments)
{
   const bool check = count == 3 && wcscmp(arguments[1], L"--check") == 0;
   if (count != 2 && !check) {
      std::fputs("usage: prismshade-depth.exe [--check] <PID>\n", stderr);
      return 2;
   }
   wchar_t *end = nullptr;
   const auto value = wcstoull(arguments[check ? 2 : 1], &end, 10);
   if (*end != L'\0' || value == 0 || value > std::numeric_limits<DWORD>::max()) return 2;
   const DWORD process = static_cast<DWORD>(value);
   stopped.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
   if (!stopped) return 1;
   wchar_t executable[MAX_PATH]{};
   GetModuleFileNameW(nullptr, executable, MAX_PATH);
   const auto logPath = std::filesystem::path(executable).parent_path() / (L"depth-viewer-" + std::to_wstring(process) + L".log");
   logFile = open_file(logPath.c_str(), L"w");
   std::thread worker(receive, process, check);
   if (check) {
      while (!controlPassed && !controlFailed) Sleep(20);
   } else {
      const HINSTANCE instance = GetModuleHandleW(nullptr);
      WNDCLASSW windowClass{};
      windowClass.lpfnWndProc = window_proc;
      windowClass.hInstance = instance;
      windowClass.lpszClassName = L"PrismShadeRawDepth";
      windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
      RegisterClassW(&windowClass);
      HWND window = CreateWindowExW(WS_EX_TOPMOST, windowClass.lpszClassName, L"PrismShade - raw depth diagnostic",
         WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT, 960, 600, nullptr, nullptr, instance, nullptr);
      if (window) {
         SetTimer(window, 1, 100, nullptr);
         MSG message{};
         while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
         }
      }
   }
   SetEvent(stopped.get());
   worker.join();
   if (logFile) std::fclose(logFile);
   if (check && !controlPassed) {
      std::fputs("Depth control failed: expected known depth followed by absent depth within 15 seconds.\n", stderr);
      return 1;
   }
   return 0;
}
