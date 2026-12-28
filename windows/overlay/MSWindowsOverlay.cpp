#include "MSOverlayRender.h"
#include "MSRecorder.h"
#include "../platform/MSOverlayDepth.h"
#include "../platform/MSProtect.h"
#include "MSFramePacer.h"
#include "MSInputShortcut.h"
#include "MSOverlayFeed.h"
#include "MSOverlayLaunch.h"
#include "MSOverlayWindow.h"
#include "MSOverlayCapture.h"
#include "MSAnselPace.h"
#include "MSWindowCapture.h"
#include "../controller/MSControlPipe.h"
#include "../platform/MSProcessLog.h"
#include "../hardening/MSSpoof.h"
#include "MSWindowsHost.h"

#include <shellapi.h>
#include <dwmapi.h>
#include <mmsystem.h>
#include <cmath>
#include <filesystem>
#include <memory>
#include <algorithm>
#include <atomic>
#include <exception>
#include <cwchar>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace prismshade::windows;

// Whether the window currently takes input, and whether the person asked for
// it. They differ while the overlay is hidden: the window must go back to
// click-through so it never eats input it cannot show, and the menu comes
// back when the overlay does.
static bool editing = false;
// When the add-on last said its menu was on screen.
static ULONGLONG menuSeenAt = 0;
// Draw cost accumulator, reported once a second with the FRAME line.
static double drawMsSum = 0.0;
static unsigned drawCount = 0;
// Client-frame accounting, cumulative and reported with the FRAME line:
// frames actually imported, client indices skipped between imports (bridge
// queue loss or stale frames), imported frames a pass did not draw, unchanged
// frames not re-imported, and the last client frame index taken.
static std::uint64_t clientFramesImported = 0;
static std::uint64_t clientFramesMissing = 0;
static std::uint64_t clientFramesVetoed = 0;
static std::uint64_t clientImportsSkipped = 0;
static std::uint64_t clientLastFrame = 0;
static bool clientFrameBaselineValid = false;
static bool editingWanted = false;
static DWORD targetPid = 0;
// Frame generation is fixed for the session from the launch environment; the
// pacer reads it from the window thread, before the renderer exists.
static bool frameGenerationEnabled = false;
static bool liveFrameGenEnabled = true;
static std::uint32_t liveFrameGenNumToGenerate = 1;
static bool liveFrameGenAllowUnderUi = true;
static bool liveFrameGenAutoBypass = true;
static bool livePerformanceMode = false;
static UpscaleMode liveUpscaleMode = UpscaleMode::Off;
static bool liveRayTracingEnabled = false;
static bool liveRayTracingWorldCache = true;
static bool lastHardwareRayTracingRan = false;
static OverlayWeatherSettings liveWeatherSettings{};
static OverlayNeuralSettings liveNeuralSettings{};
static bool lastNeuralRan = false;
static HWND targetWindow = nullptr;
// The input switch's chord: Ctrl+Home until the PrismShade add-on sends the
// one chosen in its Keybinds card, or none for its on-screen button.
static UINT inputKey = VK_HOME;
static UINT inputModifiers = MOD_CONTROL;
static bool inputChordChanged = false;
// The add-on owns the overlay key whenever it posts the chord: it registers
// the key itself and drives OverlayInputOn/Off from the visible menu. The
// overlay's own hotkey and poll are the no-addon fallback only.
static bool addonControlsInput = false;
static bool inputHotkeyRegistered = false;
static bool inputFailureLogged = false;
// True while the D3D12 bridge owns a non-layered window. Mouse messages hit
// the overlay and are forwarded to the game client coordinates (the overlay is
// aligned 1:1 with the game's client area), so click-through survives without
// WS_EX_LAYERED.
static bool bridgeWindowMode = false;
static UINT overlayMessage = 0;
// One take at a time; started and stopped from the menu.
static Recorder recorder;
static ULONGLONG lastRecordedAt = 0;
static std::uint32_t recordFps = 30;
// The size the recorder is given, kept here because the message that starts a take
// arrives on the window thread and the renderer lives in the loop.
static std::uint32_t recordWidth = 1920;
static std::uint32_t recordHeight = 1080;
static InputShortcut inputShortcut;
// The add-on's frame-rate limit and what the Performance page reads.
static FramePacer pacer;
static unsigned pacingMode = OverlayPacingDisplay;
static unsigned pacingRate = 0;
static bool pacingChanged = false;
// The output height the overlay presents at, when the game's window is smaller.
// Set once at start-up from PRISMSHADE_OUTPUT.
static UINT outputHeight = 0;
// Whether the frame's depth attachment is offered to the driver's own
// post-processing. PrismShade's effects and the driver's filters are both
// full-screen chains on this swapchain, so only one of them runs at a time.
static bool driverDepthExposed = true;
// One notice per process, not one per frame.
static bool depthNoticeLogged = false;
static OverlayFrameCounters counters;
static OverlayDepthStatus sceneDepthStatus = OverlayDepthStatus::unknown;
// Set by window messages that can move, resize or rescale the overlay; the
// render loop aligns on the next pass and clears it after its own SetWindowPos.
static bool overlayAlignmentDirty = true;

// process_window() enumerates every top-level window; polling it on every pass
// was a large slice of the overlay loop. Cache the result and refresh it on a
// short cadence, immediately when the window dies or the foreground changes.
struct TargetWindowPoll {
   DWORD pid = 0;
   HWND window = nullptr;
   HWND foreground = nullptr;
   ULONGLONG checkedAt = 0;
   bool refreshed = false;

   HWND poll(DWORD wantedPid, ULONGLONG now)
   {
      const HWND currentForeground = GetForegroundWindow();
      refreshed = false;
      if (pid != wantedPid || now - checkedAt >= 200
         || (window != nullptr && !IsWindow(window)) || foreground != currentForeground) {
         window = process_window(wantedPid);
         pid = wantedPid;
         foreground = currentForeground;
         checkedAt = now;
         refreshed = true;
      }
      return window;
   }
};

// Written by the VEH so it survives re-entry and async calls.
static FILE *g_crashLog = nullptr;

static LONG WINAPI crash_handler(EXCEPTION_POINTERS *info)
{
   FILE *log = g_crashLog;
   if (!log) return EXCEPTION_CONTINUE_SEARCH;
   const DWORD code = info->ExceptionRecord->ExceptionCode;
   // Filter: only unrecoverable hardware faults and protection violations.
   const bool hardware = code == EXCEPTION_ACCESS_VIOLATION
      || code == EXCEPTION_ILLEGAL_INSTRUCTION
      || code == EXCEPTION_STACK_OVERFLOW
      || code == EXCEPTION_IN_PAGE_ERROR
      || code == EXCEPTION_PRIV_INSTRUCTION;
   if (!hardware) return EXCEPTION_CONTINUE_SEARCH;
   const void *address = info->ExceptionRecord->ExceptionAddress;
   HMODULE module = nullptr;
   wchar_t modulePath[512]{};
   const DWORD flags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
   const bool located = GetModuleHandleExW(flags, reinterpret_cast<LPCWSTR>(address), &module) != FALSE;
   if (located) GetModuleFileNameW(module, modulePath, 512);
   const wchar_t *leaf = std::wcsrchr(modulePath, L'\\');
   const wchar_t *name = modulePath[0] == L'\0' ? L"unknown" : leaf ? leaf + 1 : modulePath;
   const auto offset = located ? reinterpret_cast<std::uintptr_t>(address) - reinterpret_cast<std::uintptr_t>(module) : 0;
   std::fprintf(log, "CRASH exception=0x%08lx address=%p module=%ls offset=0x%llx\n",
      static_cast<unsigned long>(code), address, name, static_cast<unsigned long long>(offset));
   if (code == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2) {
      const ULONG_PTR op = info->ExceptionRecord->ExceptionInformation[0];
      const ULONG_PTR target = info->ExceptionRecord->ExceptionInformation[1];
      std::fprintf(log, "CRASH detail=%s target_address=%p\n",
         op == 0 ? "read" : op == 1 ? "write" : "execute",
         reinterpret_cast<const void *>(target));
   }
   std::fflush(log);
   return EXCEPTION_CONTINUE_SEARCH;
}

// The counter frequency never changes; reading it once keeps the QPC calls in
// the render loop and the Present timing from issuing a second query each time.
static double qpc_frequency()
{
   static const double frequency = [] {
      LARGE_INTEGER value{};
      QueryPerformanceFrequency(&value);
      return static_cast<double>(value.QuadPart != 0 ? value.QuadPart : 1);
   }();
   return frequency;
}

static double steady_seconds()
{
   LARGE_INTEGER counter{};
   QueryPerformanceCounter(&counter);
   return static_cast<double>(counter.QuadPart) / qpc_frequency();
}

// The longest the window capture loop sleeps, so focus changes and window
// moves are still followed while the game shows nothing new.
constexpr double kLongestPaceWaitSeconds = 0.01;
// A due time nearer than this is not worth a timer.
constexpr double kShortestPaceWaitSeconds = 0.0005;
constexpr ULONGLONG kRefreshCheckMilliseconds = 1000;

// The refresh interval of the display showing `window`; 60 Hz when Windows
// does not say.
static double refresh_interval_seconds(HWND window)
{
   constexpr double fallback = 1.0 / 60.0;
   const HMONITOR monitor = window ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST) : nullptr;
   MONITORINFOEXW info{};
   info.cbSize = sizeof(info);
   DEVMODEW mode{};
   mode.dmSize = sizeof(mode);
   const bool described = monitor && GetMonitorInfoW(monitor, reinterpret_cast<MONITORINFO *>(&info))
      && EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode);
   // Windows reports 0 or 1 for the hardware's default rate.
   const bool rateKnown = described && mode.dmDisplayFrequency > 1;
   return rateKnown ? 1.0 / static_cast<double>(mode.dmDisplayFrequency) : fallback;
}

// The pacer's share of the configured limit: frame generation presents twice
// per draw, so a "60" limit would otherwise display about 120 fps.
static unsigned pacer_rate(unsigned configured)
{
   return frameGenerationEnabled && configured > 1 ? configured / 2 : configured;
}

// Sleeps until the capture signals a frame, the scene service asks for one,
// a message arrives, or `seconds` pass, whichever comes first.
static void wait_for_next_pass(HANDLE frameEvent, HANDLE sceneEvent, HANDLE timer, double seconds)
{
   const double bounded = std::min(seconds, kLongestPaceWaitSeconds);
   if (bounded <= 0.0) return;
   // A sub-half-millisecond remainder used to return immediately and turn the
   // loop into a busy spin; wait at least one timer tick instead.
   const double wait = bounded < kShortestPaceWaitSeconds ? 0.001 : bounded;

   HANDLE handles[3]{};
   DWORD count = 0;
   if (frameEvent) handles[count++] = frameEvent;
   if (sceneEvent) handles[count++] = sceneEvent;

   LARGE_INTEGER due{};
   due.QuadPart = -static_cast<LONGLONG>(wait * 10000000.0);
   const bool timed = timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
   if (timed) handles[count++] = timer;

   // The millisecond timeout only decides when the timer could not be set.
   const auto milliseconds = static_cast<DWORD>(std::ceil(wait * 1000.0));
   MsgWaitForMultipleObjectsEx(count, count > 0 ? handles : nullptr, milliseconds, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
}

class OverlayControl {
public:
   ~OverlayControl() {
      if (stopped_) SetEvent(stopped_.get());
      if (worker_.joinable()) worker_.join();
      if (!controller_ || WaitForSingleObject(controller_.get(), 0) == WAIT_OBJECT_0) return;
      try {
         session_.operation = ControlOperation::Report;
         session_.stage = stage_.load() == ControlStage::Failed ? ControlStage::Failed : ControlStage::Stopping;
         session_.error = error_.load();
         ControlMessage response{};
         control_exchange(session_, response, kit_);
      } catch (...) { }
   }
   bool start(ControlMessage session, const std::filesystem::path &kit, FILE *log) {
      session_ = session;
      kit_ = kit;
      stopped_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
      controller_.reset(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, session.controller.pid));
      if (!stopped_ || !controller_ || !(process_identity(controller_.get()) == session.controller)) return false;
      worker_ = std::thread([this, session, kit, log]() mutable {
         try {
            ULONGLONG failedSince = 0;
            while (WaitForSingleObject(stopped_.get(), 0) != WAIT_OBJECT_0) {
               if (WaitForSingleObject(controller_.get(), 0) == WAIT_OBJECT_0) { quit_ = true; break; }
               session.operation = ControlOperation::Report;
               session.stage = focusDenied_.exchange(false) ? ControlStage::FocusDenied : stage_.load();
               session.error = error_.load();
               ControlMessage response{};
               if (control_exchange(session, response, kit, stopped_.get())) {
                  failedSince = 0;
                  if (response.stage == ControlStage::Failed) { failure_ = response.error; quit_ = true; break; }
                  if ((response.flags & ControlShutdown) != 0) { quit_ = true; break; }
                  if ((response.flags & ControlActivate) != 0) activate_ = true;
               } else {
                  if (failedSince == 0) {
                     failedSince = GetTickCount64();
                     std::fprintf(log, "CONTROL disconnected error=%lu (retrying while controller lives)\n",
                        GetLastError());
                     std::fflush(log);
                  }
                  // The controller's single-instance control pipe can be busy
                  // for a moment (another overlay attaching, the launcher
                  // polling). The controller process handle is the liveness
                  // signal: never tear down a live overlay because a pipe
                  // exchange timed out; retry until it answers or it exits.
                  if (WaitForSingleObject(controller_.get(), 0) == WAIT_OBJECT_0) {
                     failure_ = GetLastError();
                     quit_ = true;
                     break;
                  }
               }
               if (WaitForSingleObject(stopped_.get(), 500) == WAIT_OBJECT_0) break;
            }
         } catch (const std::exception &error) { std::fprintf(log, "ERROR control worker exception: %s\n", error.what()); failure_ = ERROR_UNHANDLED_EXCEPTION; quit_ = true; }
         catch (...) { std::fputs("ERROR control worker unknown exception\n", log); failure_ = ERROR_UNHANDLED_EXCEPTION; quit_ = true; }
      });
      return true;
   }
   void report(ControlStage stage, DWORD error = 0) {
      if (stage == ControlStage::FocusDenied) { focusDenied_ = true; return; }
      error_ = error; stage_ = stage;
   }
   bool stopping() const { return quit_.load(); }
   DWORD failure() const { return failure_.load(); }
   bool activation() { return activate_.exchange(false); }

private:
   Handle stopped_;
   Handle controller_;
   std::thread worker_;
   std::atomic<ControlStage> stage_{ControlStage::Connecting};
   std::atomic<DWORD> error_{0};
   std::atomic<bool> quit_{false};
   std::atomic<bool> activate_{false};
   std::atomic<bool> focusDenied_{false};
   std::atomic<DWORD> failure_{0};
   ControlMessage session_{};
   std::filesystem::path kit_;
};

static bool attach_manual(HWND window, const std::filesystem::path &directory, FILE *log,
   ControlMessage &session, bool &duplicate, bool &controllerStopped)
{
   ControlMessage request{};
   request.renderer = process_identity(GetCurrentProcess());
   ControlStage previous = ControlStage::Stopping;
   ULONGLONG unavailableSince = 0;
   Handle observedController;
   while (IsWindow(window)) {
      if (observedController && WaitForSingleObject(observedController.get(), 0) == WAIT_OBJECT_0) {
         std::fputs("STOP controller exited while waiting for capture\n", log);
         controllerStopped = true;
         return false;
      }
      MSG message{};
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
         if (message.message == WM_QUIT) return false;
         TranslateMessage(&message); DispatchMessageW(&message);
      }
      if (!control_exchange(request, session, directory)) {
         if (unavailableSince == 0) unavailableSince = GetTickCount64();
         // The launcher opens this overlay as soon as the kit is ready, and the
         // controller spends that time waiting for the client's window.  Three
         // seconds turned that ordinary race into a modal "controller
         // unavailable" dialog on every start; the retry keeps going instead and
         // only complains when nothing has answered for this long.
         if (GetTickCount64() - unavailableSince > 20000) {
            std::fprintf(log, "ERROR controller unavailable error=%lu\n", GetLastError());
            MessageBoxW(nullptr, L"Open injector.exe from this same kit and keep its console open, then reopen the overlay. See the overlay log for details.",
               L"PrismShade controller unavailable", MB_OK | MB_ICONERROR);
            return false;
         }
      } else {
         unavailableSince = 0;
         if (!observedController) {
            observedController.reset(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, session.controller.pid));
            if (!observedController || !(process_identity(observedController.get()) == session.controller)) {
               std::fputs("STOP controller identity unavailable after discovery\n", log);
               controllerStopped = true;
               return false;
            }
         }
         if (session.stage != previous) {
            std::fprintf(log, "STATUS %s target=%u code=%u\n", control_stage_name(session.stage), session.target.pid, session.error);
            previous = session.stage;
         }
         const bool prepared = session.stage == ControlStage::Ready || session.renderer.pid != 0;
         if (prepared) {
            request.operation = ControlOperation::Register;
            request.target = session.target;
            if (!control_exchange(request, session, directory)) { request.operation = ControlOperation::Discover; continue; }
            if (session.stage == ControlStage::Failed || session.renderer.pid == 0) return false;
            duplicate = !(session.renderer == request.renderer);
            if (duplicate) {
               const BOOL allowed = AllowSetForegroundWindow(session.renderer.pid);
               std::fprintf(log, "ACTIVATE existing renderer=%u foreground-permission=%u\n", session.renderer.pid, allowed ? 1U : 0U);
            }
            return true;
         }
         if (session.stage == ControlStage::Stopping) { controllerStopped = true; return false; }
         if (session.stage == ControlStage::Failed) {
            MessageBoxW(nullptr, L"Capture is unavailable. Read the injector console for the failure and active log folder.",
               L"PrismShade capture unavailable", MB_OK | MB_ICONERROR);
            return false;
         }
      }
      Sleep(100);
   }
   return false;
}

static void request_focus(FILE *log, OverlayControl &control)
{
   targetWindow = process_window(targetPid);
   if (!targetWindow) { std::fputs("FOCUS target window unavailable\n", log); return; }
   if (IsIconic(targetWindow)) ShowWindow(targetWindow, SW_RESTORE);
   const BOOL focused = SetForegroundWindow(targetWindow);
   std::fprintf(log, "FOCUS SetForegroundWindow returned=%u target=%lu\n", focused ? 1U : 0U, targetPid);
   if (!focused) control.report(ControlStage::FocusDenied);
}

// The part of a captured frame that is the target's client area: the client
// bounds relative to the visible frame the capture delivers, clamped to it.
struct CaptureRegion { UINT left = 0; UINT top = 0; UINT width = 0; UINT height = 0; };

static bool capture_region(HWND target, UINT frameWidth, UINT frameHeight, CaptureRegion &region)
{
   RECT client{};
   RECT frame{};
   if (!target_client_bounds(target, client) || !target_frame_bounds(target, frame)) return false;
   const LONG offsetX = client.left - frame.left;
   const LONG offsetY = client.top - frame.top;
   if (offsetX < 0 || offsetY < 0) return false;
   region.left = static_cast<UINT>(offsetX);
   region.top = static_cast<UINT>(offsetY);
   if (region.left >= frameWidth || region.top >= frameHeight) return false;
   region.width = std::min(static_cast<UINT>(client.right - client.left), frameWidth - region.left);
   region.height = std::min(static_cast<UINT>(client.bottom - client.top), frameHeight - region.top);
   return region.width > 0 && region.height > 0;
}

// PRISMSHADE_CAPTURE picks the capture mechanism: "window" or "desktop". Left
// unset, the overlay chooses (ADR 0040).
static CaptureMode requested_capture_mode()
{
   wchar_t value[16]{};
   const DWORD length = GetEnvironmentVariableW(MS_WSTR(0x0101, L"PRISMSHADE_CAPTURE"), value, static_cast<DWORD>(sizeof(value) / sizeof(value[0])));
   const bool fits = length > 0 && length < sizeof(value) / sizeof(value[0]);
   return fits ? capture_mode(value) : CaptureMode::Automatic;
}

static bool client_area_region(UINT frameWidth, UINT frameHeight, CaptureRegion &region)
{
   region = {0, 0, frameWidth, frameHeight};
   return frameWidth > 0 && frameHeight > 0;
}

// PRISMSHADE_OUTPUT picks an output height the overlay presents at, larger than
// the game's own window: 1080 for a 720p client, 1440 for a 1080p one. The frame
// still comes from the capture; the draw scales it and sharpens in source pixels.
static UINT requested_output_height()
{
   wchar_t value[16]{};
   const DWORD length = GetEnvironmentVariableW(MS_WSTR(0x0102, L"PRISMSHADE_OUTPUT"), value,
      static_cast<DWORD>(sizeof(value) / sizeof(value[0])));
   if (length == 0 || length >= sizeof(value) / sizeof(value[0])) return 0;
   const UINT height = static_cast<UINT>(_wtoi(value));
   return height >= 480 && height <= 4320 ? height : 0;
}

// PRISMSHADE_BRIDGE=0 forces the old D3D11 bitblt swapchain (the fallback that
// stays in the build); anything else tries the D3D12 passthrough presenter and
// falls back to that bitblt path if any prerequisite is missing.
static bool bridge_requested()
{
   wchar_t value[16]{};
   const DWORD length = GetEnvironmentVariableW(L"PRISMSHADE_BRIDGE", value,
      static_cast<DWORD>(sizeof(value) / sizeof(value[0])));
   if (length == 0 || length >= sizeof(value) / sizeof(value[0])) return true;
   return !(value[0] == L'0' || value[0] == L'o' || value[0] == L'O'
      || value[0] == L'f' || value[0] == L'F' || value[0] == L'n' || value[0] == L'N');
}



static bool near_byte(unsigned char observed, unsigned char expected)
{
   return observed >= expected ? observed - expected <= 8 : expected - observed <= 8;
}

// The window capture control: the preview pattern is drawn into this
// process's own window, captured back through Windows.Graphics.Capture, and
// the two halves must read as the pattern's colors. It never targets Roblox.
static bool run_capture_check(HWND window, OverlayRender &renderer, FILE *log)
{
   HRESULT support = S_OK;
   const bool supported = WindowCapture::supported(support);
   std::fprintf(log, "CAPTURE check supported=%u HRESULT=0x%08lx\n", supported ? 1U : 0U, static_cast<unsigned long>(support));
   if (!supported) return false;
   WindowCapture capture;
   const ULONGLONG deadline = GetTickCount64() + 15000;
   ULONGLONG shownSince = 0;
   bool passed = false;
   while (!passed && GetTickCount64() < deadline) {
      MSG message{};
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
         if (message.message == WM_QUIT) return false;
         TranslateMessage(&message);
         DispatchMessageW(&message);
      }
      RECT client{};
      GetClientRect(window, &client);
      if (client.right > 0 && client.bottom > 0) renderer.resize(static_cast<UINT>(client.right), static_cast<UINT>(client.bottom));
      if (!renderer.draw(true, true)) {
         std::fprintf(log, "CAPTURE check draw HRESULT=0x%08lx\n", static_cast<unsigned long>(renderer.last_result()));
         return false;
      }
      if (shownSince == 0) shownSince = GetTickCount64();
      // The composition needs a few presented frames before a capture holds the pattern.
      if (GetTickCount64() - shownSince < 500) continue;
      if (!capture.active()) {
         if (!capture.start(window, renderer.device())) {
            std::fprintf(log, "CAPTURE check start HRESULT=0x%08lx\n", static_cast<unsigned long>(capture.last_result()));
            return false;
         }
         std::fprintf(log, "CAPTURE check started cursor-excluded=%u border-removed=%u\n",
            capture.cursor_excluded() ? 1U : 0U, capture.border_removed() ? 1U : 0U);
      }
      Microsoft::WRL::ComPtr<ID3D11Texture2D> frame;
      UINT frameWidth = 0;
      UINT frameHeight = 0;
      if (!capture.next_frame(frame, frameWidth, frameHeight)) continue;
      CaptureRegion region;
      if (!capture_region(window, frameWidth, frameHeight, region)) continue;
      if (!renderer.import_capture(frame.Get(), region.left, region.top, region.width, region.height)) continue;
      unsigned char left[4]{};
      unsigned char right[4]{};
      if (!renderer.read_color(region.width / 4, region.height / 2, left) || !renderer.read_color(region.width * 3 / 4, region.height / 2, right)) continue;
      // The pattern is blue (0x33, 0x66, 0xaa) on the left and orange (0xaa, 0x66, 0x33) on the right.
      passed = near_byte(left[0], 0xaa) && near_byte(left[1], 0x66) && near_byte(left[2], 0x33)
         && near_byte(right[0], 0x33) && near_byte(right[1], 0x66) && near_byte(right[2], 0xaa);
      std::fprintf(log, "CAPTURE check frame=%ux%u region=%u,%u,%ux%u left=%02x%02x%02x right=%02x%02x%02x passed=%u frames=%llu\n",
         frameWidth, frameHeight, region.left, region.top, region.width, region.height, left[2], left[1], left[0],
         right[2], right[1], right[0], passed ? 1U : 0U, capture.frames());
      std::fflush(log);
   }
   return passed;
}

// Who holds the foreground when the game does not: the window class and the
// image name of its process, for the log.
static void log_foreground(FILE *log, HWND foreground, DWORD foregroundPid, ULONGLONG elapsed)
{
   wchar_t className[64]{};
   GetClassNameW(foreground, className, 64);
   wchar_t image[MAX_PATH * 2]{};
   DWORD size = static_cast<DWORD>(sizeof(image) / sizeof(image[0]));
   Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, foregroundPid));
   const bool named = process && QueryFullProcessImageNameW(process.get(), 0, image, &size);
   const std::filesystem::path imagePath = named ? std::filesystem::path(image).filename() : std::filesystem::path(L"unknown");
   std::fprintf(log, "FOREGROUND t=%llums pid=%lu class=%ls image=%ls\n", static_cast<unsigned long long>(elapsed),
      foregroundPid, className, imagePath.c_str());
}

// Input on takes the foreground so the menu gets keys; input off hands it
// back to the game. A request to turn input off always clears the person's
// wish, so a menu closed while the game was not in front stays closed.
static void switch_input(HWND window, bool wanted)
{
   if (!wanted) editingWanted = false;
   const HWND foreground = GetForegroundWindow();
   const bool ownsForeground = foreground == targetWindow || (editing && foreground == window);
   // As in the render loop: a foreground window the person cannot see does
   // not mean they left the game, so the shortcut still applies.
   const bool active = ownsForeground || !window_shown_to_user(foreground);
   if (!targetWindow || !IsWindowVisible(window) || !active || wanted == editing) return;
   if (!set_overlay_editing(window, wanted)) return;
   editing = wanted;
   editingWanted = editing;
   SetForegroundWindow(editing ? window : targetWindow);
}

// Poll only the configured chord's held state, never the unreliable low bit.
// This handles physical keyboard input even when WM_HOTKEY is not delivered.
static void poll_input_shortcut(HWND window)
{
   if (addonControlsInput) return;
   // The registered WM_HOTKEY path handles real presses; this poll is the
   // fallback, so 60 Hz is plenty and saves five GetAsyncKeyState calls a pass.
   static ULONGLONG lastPoll = 0;
   const ULONGLONG now = GetTickCount64();
   if (lastPoll != 0 && now - lastPoll < 16) return;
   lastPoll = now;
   const auto down = [](int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; };
   const bool modifiers = down(VK_CONTROL) == ((inputModifiers & MOD_CONTROL) != 0)
      && down(VK_SHIFT) == ((inputModifiers & MOD_SHIFT) != 0)
      && down(VK_MENU) == ((inputModifiers & MOD_ALT) != 0)
      && (down(VK_LWIN) || down(VK_RWIN)) == ((inputModifiers & MOD_WIN) != 0);
   const bool held = inputKey != 0 && down(static_cast<int>(inputKey)) && modifiers;
   // The chord has to work while the menu is closed - that is what it opens -
   // so the poll is live for as long as the overlay runs, not only while its
   // window is visible.
   if (inputShortcut.poll(held, true)) switch_input(window, !editing);
}

// Registers the chord; a new chord from the add-on replaces the old one at once.
static void sync_input_hotkey(HWND window, FILE *log)
{
   if (addonControlsInput) {
      if (inputHotkeyRegistered) {
         // Finalize any active capture cleanly before CRT static destructors run
   // (avoiding MFShutdown / worker-thread join deadlocks during process exit).
   if (recorder.active()) {
      recorder.stop();
   }
   UnregisterHotKey(window, OverlayInputHotkey);
         inputHotkeyRegistered = false;
      }
      inputChordChanged = false;
      return;
   }
   if (inputChordChanged) {
      if (inputHotkeyRegistered) UnregisterHotKey(window, OverlayInputHotkey);
      inputHotkeyRegistered = false;
      inputFailureLogged = false;
      inputChordChanged = false;
      std::fprintf(log, "INPUT chord key=%u modifiers=%u\n", inputKey, inputModifiers);
      std::fflush(log);
   }
   // Registered whether or not the menu is up: the chord is how the menu is
   // opened, so gating it on the menu being visible made it dead on arrival.
   const bool wanted = inputKey != 0;
   if (wanted && !inputHotkeyRegistered) {
      inputHotkeyRegistered = RegisterHotKey(window, OverlayInputHotkey, inputModifiers | MOD_NOREPEAT, inputKey) != FALSE;
      if (!inputHotkeyRegistered && !inputFailureLogged) {
         std::fprintf(log, "INPUT key=%u modifiers=%u unavailable: another program registered it\n", inputKey, inputModifiers);
         std::fflush(log);
         inputFailureLogged = true;
      }
   } else if (!wanted && inputHotkeyRegistered) {
      // Finalize any active capture cleanly before CRT static destructors run
   // (avoiding MFShutdown / worker-thread join deadlocks during process exit).
   if (recorder.active()) {
      recorder.stop();
   }
   UnregisterHotKey(window, OverlayInputHotkey);
      inputHotkeyRegistered = false;
   }
}

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM key, LPARAM data)
{
   if (message == WM_CLOSE) { DestroyWindow(window); return 0; }
   if (message == WM_DESTROY) { PostQuitMessage(0); return 0; }
   if (message == WM_DISPLAYCHANGE || message == WM_DPICHANGED || message == WM_WINDOWPOSCHANGED
      || message == WM_SIZE || message == WM_DWMCOMPOSITIONCHANGED) {
      overlayAlignmentDirty = true;
   }
   if (message == WM_HOTKEY && key == static_cast<WPARAM>(OverlayInputHotkey)) {
      if (inputShortcut.message(true)) switch_input(window, !editing);
      return 0;
   }
   if (overlayMessage != 0 && message == overlayMessage) {
      if (key == OverlayInputChord) {
         inputKey = static_cast<UINT>(data & 0xFFFF);
         inputModifiers = static_cast<UINT>((data >> 16) & 0xFFFF);
         inputChordChanged = true;
         addonControlsInput = true;
      } else if (key == OverlayInputOn || key == OverlayInputOff) {
         switch_input(window, key == OverlayInputOn);
      } else if (key == OverlayFramePacing) {
         const auto request = static_cast<std::uint64_t>(data);
         pacingMode = static_cast<unsigned>(request & 0xFF);
         pacingRate = static_cast<unsigned>((request >> 8) & 0xFFFFFF);
         const FramePacing pacing = pacingMode == OverlayPacingMatchGame ? FramePacing::match_game
            : pacingMode == OverlayPacingLimited ? FramePacing::limited : FramePacing::display;
         // Frame generation issues two Presents per draw, so the pacer gets half
         // the configured rate or a "60" limit would display about 120 fps.
         pacer.configure(pacing, pacer_rate(pacingRate));
         pacingChanged = true;
      } else if (key == OverlayDriverDepth) {
         // The add-on re-states this whenever PrismShade's effect state is set. Writing
         // the same line every time buried the one line a failed depth session needs,
         // so the log only moves when the answer does.
         const bool expose = data != 0;
         if (expose != driverDepthExposed && g_crashLog != nullptr) {
            driverDepthExposed = expose;
            std::fprintf(g_crashLog, "DEPTH driver=%s\n", expose ? "exposed" : "withheld");
            std::fflush(g_crashLog);
         }
         driverDepthExposed = expose;
      } else if (key == OverlayMenu) {
         menuSeenAt = GetTickCount64();
      } else if (key == OverlayRecord) {
         if (data != 0) {
            if (!recorder.active()) {
               wchar_t folder[MAX_PATH]{};
               wchar_t captures[MAX_PATH]{};
               const DWORD folderLength = GetEnvironmentVariableW(L"USERPROFILE", folder, MAX_PATH);
               // A truncated path would create a folder under a bogus name and
               // record somewhere the Captures page never lists.
               const bool haveFolder = folderLength > 0 && folderLength < MAX_PATH
                  && _snwprintf_s(captures, MAX_PATH, _TRUNCATE, L"%ls\\Videos\\PrismShade Captures", folder) > 0;
               if (haveFolder) {
                  std::filesystem::path take = captures;
                  SYSTEMTIME stamp{};
                  GetLocalTime(&stamp);
                  wchar_t name[64]{};
                  _snwprintf_s(name, 64, _TRUNCATE, L"take-%04u%02u%02u-%02u%02u%02u", stamp.wYear, stamp.wMonth,
                     stamp.wDay, stamp.wHour, stamp.wMinute, stamp.wSecond);
                  take /= name;
                  std::string problem;
                  RECT client{};
                  if (IsWindow(window) && GetClientRect(window, &client) && client.right > 0 && client.bottom > 0) {
                     recordWidth = static_cast<std::uint32_t>(client.right);
                     recordHeight = static_cast<std::uint32_t>(client.bottom);
                  }
                  // The rate the take is written on, set by the launcher.
                  std::uint32_t fps = 30;
                  {
                     wchar_t rate[16]{};
                     if (GetEnvironmentVariableW(MS_WSTR(0x0103, L"PRISMSHADE_RECORD_FPS"), rate, 16) > 0) {
                        const long asked = wcstol(rate, nullptr, 10);
                        if (asked >= 90) fps = 120;
                        else if (asked >= 45) fps = 60;
                     }
                  }
                  if (recorder.start(take, recordWidth, recordHeight, fps, problem)) {
                     recordFps = fps;
                     lastRecordedAt = 0;
                     std::FILE *takeFile = nullptr;
                     if (_wfopen_s(&takeFile, (take / "take.json").c_str(), L"wb") == 0 && takeFile != nullptr) {
                        std::fprintf(takeFile, "{\n  \"fps\": %u,\n  \"width\": %u,\n  \"height\": %u\n}\n", fps,
                           recordWidth, recordHeight);
                        std::fclose(takeFile);
                     }
                     if (g_crashLog != nullptr) {
                        std::fprintf(g_crashLog, "RECORD start folder=%ls fps=%u video=%s\n", take.c_str(), fps,
                           recorder.videoState().c_str());
                     }
                  } else if (g_crashLog != nullptr) {
                     std::fprintf(g_crashLog, "RECORD start failed reason=%s\n", problem.c_str());
                  }
               } else if (g_crashLog != nullptr) {
                  std::fputs("RECORD start failed reason=the capture folder is unavailable\n", g_crashLog);
               }
            }
         } else if (recorder.active()) {
            recorder.stop();
            if (g_crashLog != nullptr) {
               std::fprintf(g_crashLog, "RECORD stop frames=%llu bytes=%llu\n",
                  static_cast<unsigned long long>(recorder.frames()),
                  static_cast<unsigned long long>(recorder.bytes()));
               std::fflush(g_crashLog);
            }
         }
      } else if (key == OverlayDepth) {
         return static_cast<LRESULT>(sceneDepthStatus);
      } else if (key == OverlayCounters) {
         return reinterpret_cast<LRESULT>(&counters);
      } else if (key == OverlayFrameGenConfig) {
         const std::uint32_t packed = static_cast<std::uint32_t>(data);
         liveFrameGenEnabled = (packed & 1u) != 0;
         liveFrameGenAllowUnderUi = (packed & 2u) != 0;
         liveFrameGenAutoBypass = (packed & 64u) != 0;
         livePerformanceMode = (packed & 128u) != 0;
         const std::uint32_t rawMode = (packed >> 16) & 0x0Fu;
         if (rawMode >= 1u && rawMode <= 6u) {
            liveUpscaleMode = static_cast<UpscaleMode>(rawMode);
         } else if ((packed & 4u) != 0) {
            liveUpscaleMode = UpscaleMode::NativeAA;
         } else {
            liveUpscaleMode = UpscaleMode::Off;
         }
         const std::uint32_t numGen = (packed >> 8) & 0xFFu;
         liveFrameGenNumToGenerate = std::clamp(numGen > 0 ? numGen : 1u, 1u, 5u);
         if ((packed & 32u) != 0) {
            liveRayTracingEnabled = (packed & 8u) != 0;
            liveRayTracingWorldCache = (packed & 16u) != 0;
         }
      } else if (key == OverlayWeatherConfig) {
         const auto *incoming = reinterpret_cast<const OverlayWeatherSettings *>(data);
         if (incoming != nullptr && incoming->size >= sizeof(OverlayWeatherSettings)) {
            liveWeatherSettings = *incoming;
         }
      } else if (key == OverlayNeuralConfig) {
         const auto *incoming = reinterpret_cast<const OverlayNeuralSettings *>(data);
         if (incoming != nullptr && incoming->size >= sizeof(OverlayNeuralSettings)) {
            liveNeuralSettings = *incoming;
         }
      }
      return 0;
   }
   if (message == WM_DWMCOMPOSITIONCHANGED && targetPid != 0) {
      if (!configure_overlay_window(window)) ShowWindow(window, SW_HIDE);
      return 0;
   }
   if (message == WM_ERASEBKGND && targetPid != 0) return 1;
   if (bridgeWindowMode && !editing && targetPid != 0 && targetWindow != nullptr
       && message >= WM_MOUSEFIRST && message <= WM_MOUSELAST) {
      // Non-layered transparent windows do not cross-process pass mouse input
      // through on modern Windows; forward the same client/screen coordinates
      // to the game (overlay bounds == target client bounds).
      (void)PostMessageW(targetWindow, message, key, data);
      return 0;
   }
   if (message == WM_NCHITTEST && targetPid != 0 && !editing) {
      return bridgeWindowMode ? HTCLIENT : HTTRANSPARENT;
   }
   if (message == WM_MOUSEACTIVATE && targetPid != 0 && !editing) return MA_NOACTIVATE;
   return DefWindowProcW(window, message, key, data);
}

// The built-in PrismShadeColor look from the kit's saved preset, sent to the
// client stub so the under-UI pass matches the over-UI effect chain. Missing
// or malformed values keep the built-in defaults.
static OverlayFeed::UnderUiParams read_under_ui_params(const wchar_t *preset_path)
{
   std::filesystem::path path;
   if (preset_path != nullptr && preset_path[0] != L'\0') {
      path = preset_path;
   } else {
      wchar_t exePath[MAX_PATH]{};
      if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) return OverlayFeed::UnderUiParams{};
      path = exePath;
      path.replace_filename(L"PrismShadePreset.ini");
   }
   // Cache parsed params keyed on (path, file size, last write time) so the
   // 500 ms poll only does a single Win32 GetFileAttributesExW stat when unchanged.
   static std::wstring cachedPath;
   static ULONGLONG cachedSize = 0;
   static FILETIME cachedWriteTime{};
   static bool cacheValid = false;
   static OverlayFeed::UnderUiParams cachedLook{};
   WIN32_FILE_ATTRIBUTE_DATA attr{};
   if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attr)) {
      const ULONGLONG fileSize = (static_cast<ULONGLONG>(attr.nFileSizeHigh) << 32) | attr.nFileSizeLow;
      if (cacheValid && cachedPath == path.native() && cachedSize == fileSize
          && CompareFileTime(&cachedWriteTime, &attr.ftLastWriteTime) == 0) {
         return cachedLook;
      }
      cachedPath = path.native();
      cachedSize = fileSize;
      cachedWriteTime = attr.ftLastWriteTime;
   } else {
      cacheValid = false;
      return OverlayFeed::UnderUiParams{};
   }

   OverlayFeed::UnderUiParams look;
   FILE *file = nullptr;
   if (_wfopen_s(&file, path.c_str(), L"rb") != 0 || file == nullptr) return look;
   char line[256];
   bool inColour = false;
   while (std::fgets(line, sizeof(line), file) != nullptr) {
      char *p = line;
      while (*p == ' ' || *p == '\t') ++p;
      if (*p == '[') {
         inColour = std::strncmp(p, "[PrismShadeColor.fx]", 20) == 0;
         continue;
      }
      if (!inColour) continue;
      char *equals = std::strchr(p, '=');
      if (equals == nullptr) continue;
      *equals = '\0';
      char *key = p;
      size_t length = std::strlen(key);
      while (length > 0 && (key[length - 1] == ' ' || key[length - 1] == '\t'
             || key[length - 1] == '\r' || key[length - 1] == '\n')) {
         key[--length] = '\0';
      }
      const float value = static_cast<float>(std::strtod(equals + 1, nullptr));
      if (std::strcmp(key, "PS_Saturation") == 0) look.saturation = value;
      else if (std::strcmp(key, "PS_Contrast") == 0) look.contrast = value;
      else if (std::strcmp(key, "PS_Exposure") == 0) look.exposure = value;
      else if (std::strcmp(key, "PS_Sharpness") == 0) look.sharpness = value;
      else if (std::strcmp(key, "PS_Vignette") == 0) look.vignette = value;
   }
   std::fclose(file);
   cachedLook = look;
   cacheValid = true;
   return look;
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, wchar_t *, int)
{
   wchar_t executable[32768]{};
   GetModuleFileNameW(nullptr, executable, 32768);
   const auto directory = std::filesystem::path(executable).parent_path();
   SetCurrentDirectoryW(directory.c_str());
   // The feed thread waits on an event every few milliseconds.  Without a 1 ms
   // timer period that wait rounds up to the 15.6 ms system tick, which capped
   // the whole overlay at ~64 imports a second against a 240 fps client.
   timeBeginPeriod(1);
   // Opt out of Windows 11 EcoQoS / background power throttling so going AFK
   // (no input to this non-foreground click-through window) does not throttle
   // timer resolution or GPU present pacing and cause stuttering.
   {
      PROCESS_POWER_THROTTLING_STATE throttling{};
      throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
      throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED
         | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
      throttling.StateMask = 0;
      (void)SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling,
         &throttling, sizeof(throttling));
      (void)SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED);
   }
   ProcessLog processLog(directory, L"overlay");
   // The overlay hosts PrismShade and the frame generation; it gets the same refusal
   // checks as the controller, without the header wipe (PrismShade reads them).
   prismshade::windows::spoof::attach_log(processLog.file());
   prismshade::windows::spoof::apply("overlay", false);
   FILE *log = processLog.file();
   if (!log) {
      MessageBoxW(nullptr, L"Cannot create a log in the kit folder or LOCALAPPDATA\\PrismShade\\Logs.", L"PrismShade log failure", MB_OK | MB_ICONERROR);
      return 1;
   }
   g_crashLog = log;
   PVOID veh = AddVectoredExceptionHandler(1, crash_handler);
   try {
   int count = 0;
   wchar_t **arguments = CommandLineToArgvW(GetCommandLineW(), &count);
   if (!arguments) { std::fprintf(log, "ERROR command line parsing error=%lu\n", GetLastError()); return 1; }
   const OverlayLaunch launch = overlay_launch(count, arguments);
   LocalFree(arguments);
   if (launch.mode == OverlayMode::Invalid) { std::fputs("ERROR invalid launch arguments\n", log); return 2; }
   const bool check = launch.mode == OverlayMode::Check || launch.mode == OverlayMode::ManualCheck;
   const bool captureCheck = launch.mode == OverlayMode::CaptureCheck;
   const bool preview = launch.mode == OverlayMode::Setup || captureCheck;
   const bool manual = launch.mode == OverlayMode::Manual || launch.mode == OverlayMode::ManualCheck;
   targetPid = launch.pid;
   std::fprintf(log, "START mode=%s target=%lu\n", captureCheck ? "capture-check" : preview ? "setup" : check ? "check" : manual ? "manual" : "game", targetPid);
   SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
   outputHeight = requested_output_height();
   const bool frameGeneration = [] {
      wchar_t value[8]{};
      return GetEnvironmentVariableW(MS_WSTR(0x0104, L"PRISMSHADE_FRAMEGEN"), value,
         static_cast<DWORD>(sizeof(value) / sizeof(value[0]))) > 0 && value[0] != L'0';
   }();
   const FrameGenMode frameGenMode = [&] {
      wchar_t value[32]{};
      const DWORD length = GetEnvironmentVariableW(L"PRISMSHADE_FRAMEGEN_MODE", value,
         static_cast<DWORD>(std::size(value)));
      if (length > 0 && length < std::size(value)) {
         return parse_framegen_mode(value);
      }
      return frameGeneration ? FrameGenMode::Auto : FrameGenMode::Off;
   }();
   const bool frameGenRequested = frameGeneration || frameGenMode != FrameGenMode::Off;
   const bool mvDebug = [] {
      wchar_t value[8]{};
      return GetEnvironmentVariableW(L"PRISMSHADE_MV_DEBUG", value,
         static_cast<DWORD>(sizeof(value) / sizeof(value[0]))) > 0 && value[0] != L'0';
   }();
   frameGenerationEnabled = frameGeneration;
   WNDCLASSW windowClass{};
   windowClass.lpfnWndProc = window_proc;
   windowClass.hInstance = instance;
   windowClass.lpszClassName = RendererWindowClass;
   windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
   RegisterClassW(&windowClass);
   overlayMessage = RegisterWindowMessageW(OverlayMessage);
   const DWORD extended = preview ? 0 : OverlayExtendedStyle;
   const DWORD style = preview ? WS_OVERLAPPEDWINDOW : OverlayWindowStyle;
   HWND window = CreateWindowExW(extended, windowClass.lpszClassName,
      captureCheck ? L"PrismShade window capture control" : preview ? L"PrismShade PrismShade setup preview - Home opens PrismShade" : L"PrismShade overlay",
      style, 100, 100, 960, 600, nullptr, nullptr, instance, nullptr);
   if (!window) { std::fprintf(log, "ERROR CreateWindowEx error=%lu\n", GetLastError()); return 1; }

   // Normal sessions stay capturable so Snipping Tool, PrintScreen and display
   // capture/screenshare include the shader output. Our own capture (window or
   // desktop fallback) excludes the overlay only while it is running, below.
   if (!preview) {
      DWORD affinity = 0x00000011u;
      if (!GetWindowDisplayAffinity(window, &affinity)) affinity = 0;
      std::fprintf(log, "CAPTURE overlay-excluded=%u\n", affinity == 0x00000011u ? 1U : 0U);
   }
   ControlMessage session{};
   OverlayControl control;
   bool duplicate = false;
   bool controllerStopped = false;
   if (manual && !attach_manual(window, directory, log, session, duplicate, controllerStopped)) {
      if (IsWindow(window)) DestroyWindow(window);
      return controllerStopped ? 0 : 1;
   }
   if (duplicate) { DestroyWindow(window); return 0; }
   Handle target;
   if (!preview) {
      if (manual) targetPid = session.target.pid;
      target.reset(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, targetPid));
      if (!target || (manual && !(process_identity(target.get()) == session.target))) {
         std::fprintf(log, "ERROR target identity/open failed target=%lu error=%lu\n", targetPid, GetLastError());
         DestroyWindow(window); return 1;
      }
      std::fprintf(log, "TARGET pid=%lu creation=%llu renderer=%lu\n", targetPid,
         static_cast<unsigned long long>(process_identity(target.get()).creation), GetCurrentProcessId());
      if (manual && !control.start(session, directory, log)) {
         std::fprintf(log, "ERROR control worker start error=%lu\n", GetLastError()); DestroyWindow(window); return 1;
      }
      if (manual) request_focus(log, control);
   }
   // The controller says which path the session uses for color: the hook
   // runtime's keyed-mutex pipe, or window capture (ADR 0038).  Depth comes
   // from the external host on both paths.
   // Capture the window only when the session has no colour feed.  The hook
   // runtime publishes colour over its pipe, and capturing as well would
   // duplicate it; a manual session whose pipe stays silent switches to
   // capture in the loop below, because depth needs a colour frame to sit on.
   // Client colour is preferred (paired 1:1 with scene depth, no WGC border),
   // but window capture stays available as the fallback colour source when the
   // client bridge is late or absent. The loop pauses capture as soon as client
   // colour is live. PRISMSHADE_ALLOW_WGC=0 opts out explicitly.
   const bool allowWindowCapture = [] {
      wchar_t value[8]{};
      const DWORD length = GetEnvironmentVariableW(L"PRISMSHADE_ALLOW_WGC", value, 8);
      return !(length == 1 && value[0] == L'0');
   }();
   bool windowCapture = allowWindowCapture && manual && (session.flags & ControlWindowCapture) != 0;
   const CaptureMode captureMode = requested_capture_mode();
   // Shared by the startup decision and the loop's fallback so the support
   // probe and its log line happen exactly once per attempt.
   bool captureDeclined = false;
   bool overlayExcluded = false;
   const auto set_capture_exclusion = [&](bool excluded) {
      if (preview || excluded == overlayExcluded) return;
      const DWORD wanted = excluded ? 0x00000011u /* WDA_EXCLUDEFROMCAPTURE */ : 0u /* WDA_NONE */;
      if (!SetWindowDisplayAffinity(window, wanted)) return;
      overlayExcluded = excluded;
      if (log) {
         std::fprintf(log, "CAPTURE overlay-excluded=%u\n", excluded ? 1U : 0U);
         std::fflush(log);
      }
   };
   const auto begin_window_capture = [&]() -> bool {
      if (captureDeclined) return false;
      HRESULT support = S_OK;
      // Desktop capture needs no window capture, so only the other modes
      // depend on this Windows offering it.
      const bool desktopOnly = captureMode == CaptureMode::Desktop;
      const bool supported = desktopOnly || WindowCapture::supported(support);
      std::fprintf(log, "CAPTURE mode=%s target=%lu supported=%u HRESULT=0x%08lx\n",
         captureMode == CaptureMode::Desktop ? "desktop" : captureMode == CaptureMode::Window ? "window" : "automatic",
         targetPid, supported ? 1U : 0U, static_cast<unsigned long>(support));
      if (!supported) {
         captureDeclined = true;
         control.report(ControlStage::Failed, static_cast<DWORD>(support));
         MessageBoxW(nullptr, L"This Windows does not offer window capture (Windows 10 version 1903 or later is needed). See the overlay log.",
            L"PrismShade capture unavailable", MB_OK | MB_ICONERROR);
         return false;
      }
      return true;
   };
   if (windowCapture && !begin_window_capture()) { DestroyWindow(window); return 1; }
   if (!preview) {
      if (!configure_overlay_window(window)) {
         if (log) std::fputs("ERROR layered window configuration failed\n", log);
         DestroyWindow(window);
         return 1;
      }
   }
   OverlayFeed feed(targetPid);
   bool colorFeedWanted = !preview && !windowCapture; const bool depthFeedWanted = !preview; const bool feedWanted = depthFeedWanted;
   if (feedWanted && !feed.start(log)) { std::fprintf(log, "ERROR feed startup error=%lu\n", GetLastError()); control.report(ControlStage::Failed, GetLastError()); DestroyWindow(window); return 1; }
   OverlayCapture capture(window, captureMode);
   HRESULT loggedCaptureResult = S_OK;
   CaptureRegion loggedRegion;
   // The region the live capture is anchored to. When the client changes shape -
   // windowed to fullscreen, a resolution change, a DPI move - the offsets are
   // recomputed for the new frame, but the running capture keeps the geometry it
   // started with and every frame after is cut in the wrong place until something
   // restarts it. That is the shifted image that pressing F11 twice used to fix.
   CaptureRegion activeRegion;
   bool haveActiveRegion = false;
   ULONGLONG firstImportAt = 0;
   bool reanchored = false;
   std::unique_ptr<OverlayRender> renderer;
   HMODULE engineModule = nullptr;
   bool engineLoadTried = false;
   using UnderUiFn = int (*)();
   // Resolved from the engine module beside the overlay; null means off.
   UnderUiFn underUiFn = nullptr;
   using RenderSceneFn = int (*)(void *, void *, unsigned long long);
   RenderSceneFn renderSceneFn = nullptr;
   using RenderSceneExFn = int (*)(void *, void *, void *, unsigned long long);
   RenderSceneExFn renderSceneExFn = nullptr;
   using SceneReadyFn = int (*)(int, int);
   SceneReadyFn sceneReadyFn = nullptr;
   using PresetPathFn = int (*)(wchar_t *, int);
   PresetPathFn presetPathFn = nullptr;
   using SetUnderUiActiveFn = void (*)(int);
   SetUnderUiActiveFn setUnderUiActiveFn = nullptr;
   // Measured camera plumbing: the proxy decides whether anything wants the
   // camera, the stub publishes it, and the proxy hands it to the engine runtime.
   using CameraWantedFn = int (*)();
   CameraWantedFn cameraWantedFn = nullptr;
   using SetFrameCameraFn = void (*)(const float *, float, float, float, float, float, int);
   SetFrameCameraFn setFrameCameraFn = nullptr;
   using UsesRayTraceFn = int (*)();
   UsesRayTraceFn usesRayTraceMaskFn = nullptr;
   using UsesMotionFn = int (*)();
   UsesMotionFn usesMotionFn = nullptr;
   using SetRayTraceTextureFn = void (*)(void *);
   SetRayTraceTextureFn setRayTraceTextureFn = nullptr;
   SetRayTraceTextureFn setRayTraceGiTextureFn = nullptr;
   bool cameraInvalidSent = false;
   const auto shutdown_engine = [&engineModule]() {
      if (engineModule == nullptr) return;
      using ShutdownFn = void (*)();
      const auto shutdown = reinterpret_cast<ShutdownFn>(reinterpret_cast<void *>(
         GetProcAddress(engineModule, "PrismShadeShutdownEngine")));
      if (shutdown != nullptr) shutdown();
   };
   std::uint64_t sceneLastServicedFrame = 0;
   std::uint64_t sceneColourHandle = 0;
   std::uint64_t sceneDepthHandle = 0;
   Microsoft::WRL::ComPtr<ID3D11Texture2D> sceneColourTexture;
   Microsoft::WRL::ComPtr<ID3D11Texture2D> sceneDepthTexture;
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> sceneColourSrv;
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> sceneDepthSrv;
   UINT sceneDepthWidth = 0;
   UINT sceneDepthHeight = 0;
   Microsoft::WRL::ComPtr<IDXGIKeyedMutex> sceneColourMutex;
   const auto release_scene_textures = [&]() {
      if (renderer) renderer->invalidate_weather_views();
      feed.clear_scene_ack();
      sceneColourMutex.Reset();
      sceneDepthSrv.Reset();
      sceneColourSrv.Reset();
      sceneDepthTexture.Reset();
      sceneColourTexture.Reset();
      sceneColourHandle = 0;
      sceneDepthHandle = 0;
      sceneDepthWidth = 0;
      sceneDepthHeight = 0;
   };
   ColorFrame color{};
   // The recorder reads the overlay's own window while a take runs: it is the
   // only surface PrismShade's effects are already on. Falls back to the captured
   // game frame when the capture cannot start.
   std::unique_ptr<WindowCapture> recordWindow;
   bool recordSelfTried = false;
   DepthHeader depth{};
   std::vector<float> pixels;
   bool depthReady = false;
   bool depthPacketSeen = false;
   std::uint64_t sharedDepthLogged = 0;
   bool colorControl = false;
   bool depthControl = false;
   bool depthRenderControl = false;
   Handle positiveDepth;
   if (check) {
      const auto name = L"Local\\PrismShadePositiveDepth-" + std::to_wstring(targetPid);
      positiveDepth.reset(OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str()));
   }
   bool hideLogged = false;
   bool passed = false;
   bool done = false;
   bool fatal = false;
   DWORD loggedColorError = MAXDWORD;
   DWORD loggedDepthError = MAXDWORD;
   HRESULT loggedImportResult = S_OK;
   std::uint64_t copiedTime = 0;
   bool gameFramePending = false;
   // Client colour hand-off from the bridge queue: the last frame the renderer
   // imported, plus a frame popped from the queue that still needs its import
   // (retried on a busy keyed mutex instead of being skipped for a newer one).
   bool importedColourValid = false;
   std::uint64_t importedColourIndex = 0;
   std::uint64_t importedColourSession = 0;
   std::uint64_t importedColourGeneration = 0;
   std::uint64_t importedColourHandle = 0;
   bool colourAwaitingImport = false;
   std::uint64_t renderingAdapter = 0;
   const char *windowState = nullptr;
   bool loggedUnderUi = false;
   bool loggedUnderUiRequested = false;
   bool loggedUnderUiEffective = false;
   RECT loggedBounds{};
   const ULONGLONG started = GetTickCount64();
   const ULONGLONG deadline = started + 18000;
   // A focus change shorter than this keeps the overlay up: a tooltip, a
   // notification or a window that takes the foreground for a moment.
   constexpr ULONGLONG inactiveGraceMilliseconds = 300;
   ULONGLONG inactiveSince = 0;
   DWORD loggedCloakedPid = 0;
   ULONGLONG refreshCheckedAt = 0;
   double loggedRefreshInterval = 0.0;
   RECT lastAlignedBounds{};
   bool haveAlignedBounds = false;
   bool lastAlignedShown = false;
   char uiScaleValue[32]{};
   bool uiScaleInitialized = false;
   TargetWindowPoll targetPoll;
   bool depthStatusLogged = false;
   ULONGLONG depthStatusLoggedAt = 0;
   unsigned loggedDepthReason = 0;
   UINT loggedDepthWidth = 0;
   UINT loggedDepthHeight = 0;
   bool loggedDepthReady = false;
   bool loggedDepthValidated = false;
   bool loggedDepthShared = false;
   bool depthSourceLogged = false;
   ULONGLONG depthSourceLoggedAt = 0;
   bool loggedDepthSourceShared = false;
   long loggedDepthSourceError = 0;
   UINT loggedDepthSourceWidth = 0;
   UINT loggedDepthSourceHeight = 0;
   // The capture path's pacing timer: the high-resolution kind wakes within
   // a fraction of a millisecond rather than on the 15.6 ms system tick.
   Handle paceTimer(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));
   if (!paceTimer) paceTimer.reset(CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS));
   // Display pacing needs the refresh interval on every colour path, not only
   // window capture, so the hook path stops drawing and presenting every pass.
   pacer.set_refresh_interval(refresh_interval_seconds(window));
   if (log) {
      std::fprintf(log, "PACING refresh=%.2fHz\n", 1.0 / refresh_interval_seconds(window));
      std::fflush(log);
   }
   while (!done) {
      const double passStarted = steady_seconds();
      {
         static double lastPassLog = 0.0;
         static int passCount = 0;
         ++passCount;
         if (lastPassLog != 0.0 && passStarted - lastPassLog >= 1.0) {
            std::fprintf(log, "PASSES %d/s\n", passCount);
            std::fflush(log);
            lastPassLog = passStarted;
            passCount = 0;
         } else if (lastPassLog == 0.0) {
            lastPassLog = passStarted;
            passCount = 0;
         }
      }
      // Ansel's page sets its own pace; re-point its waits at the display period
      // once a second, so it is patched as soon as the module appears.
      {
         static ULONGLONG anselPaceAt = 0;
         const ULONGLONG anselNow = GetTickCount64();
         if (anselNow - anselPaceAt >= 1000) {
            anselPaceAt = anselNow;
            DEVMODEW mode{};
            mode.dmSize = sizeof(mode);
            UINT hz = 0;
            if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1) {
               hz = mode.dmDisplayFrequency;
            }
            if (pace_ansel(hz, window) && log != nullptr) {
               std::fprintf(log, "ANSEL pace=changed hz=%u\n", hz);
               std::fflush(log);
            }
         }
      }
      MSG message{};
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
         if (message.message == WM_QUIT) done = true;
         TranslateMessage(&message);
         DispatchMessageW(&message);
      }
      if (done || (!preview && WaitForSingleObject(target.get(), 0) == WAIT_OBJECT_0)) break;
      if (manual && control.stopping()) {
         std::fprintf(log, "STOP controller exited, requested shutdown or disconnected code=%lu\n", control.failure());
         fatal = control.failure() != 0;
         break;
      }
      if (manual && control.activation()) request_focus(log, control);
      if (depthFeedWanted && (feed.color_error() != loggedColorError || feed.depth_error() != loggedDepthError)) {
         loggedColorError = feed.color_error(); loggedDepthError = feed.depth_error();
         std::fprintf(log, "PIPE color-error=%lu depth-error=%lu (0=connected)\n", loggedColorError, loggedDepthError);
      }
      if (feed.failure() != 0) { std::fprintf(log, "ERROR feed worker failure code=%lu\n", feed.failure()); control.report(ControlStage::Failed, feed.failure()); fatal = true; break; }
      if (check && GetTickCount64() > deadline) break;
      // No colour producer: capture the window instead, so the depth take has
      // something to composite onto.  A session with a working colour pipe
      // never gets here and never pays for capture.
      //
      // The stub arms its colour ring two seconds after the first bind, so a 1.5 s
      // deadline guaranteed this fallback fired first and locked the session onto
      // window capture - a compositor grab that is one to two frames behind the
      // live depth it is composited with.  Wait past the producer's own arming.
      // The client's own colour, copied into a shared surface by the depth stub.
      // It costs no window capture, pairs with the client's own frame instead of
      // arriving one composition late, and falls back on its own: while it stops
      // arriving, the capture below is what the session sees again.
      ColorFrame bridgeLatest{};
      const bool clientColour = !preview && feed.bridge_color(bridgeLatest);
      // The bridge queue is FIFO and one frame per take.  A renderer that is
      // about to be created still needs one frame for its adapter, so take it
      // here; every later frame is taken right before its import below.
      bool colourTakenThisPass = false;
      if (clientColour && !renderer) {
         ColorFrame queued{};
         if (feed.take_bridge_color(queued)) {
            color = queued;
            colourTakenThisPass = true;
            colourAwaitingImport = true;
         } else {
            color = bridgeLatest;
            colourAwaitingImport = false;
         }
      }
      // Once client colour has arrived, a transient gap must not re-arm the
      // capture: the release below then fights this block and the capture starts
      // and stops every pass - measured 6000 attempts in 90 seconds, and 27 fps
      // against a 120 Hz client.  A gap longer than three seconds is a real loss.
      static ULONGLONG colourSeenTick = 0;
      if (clientColour) colourSeenTick = GetTickCount64();
      const bool colourLost = GetTickCount64() - colourSeenTick > 3000;
      if (allowWindowCapture && !windowCapture && colorFeedWanted && feed.color_error() != 0
         && GetTickCount64() - started > 6000 && colourLost) {
         std::fprintf(log, "CAPTURE colour feed silent after %llu ms, capturing the window\n",
            static_cast<unsigned long long>(GetTickCount64() - started));
         if (begin_window_capture()) {
            windowCapture = true;
            colorFeedWanted = false;
            const double interval = refresh_interval_seconds(window);
            pacer.set_refresh_interval(interval);
            if (renderer) renderer->set_display_refresh(interval);
         }
      }
      // The client's own colour, copied into a shared surface by the depth stub.
      // It costs no window capture, pairs with the client's own frame instead of
      // arriving one composition late, and falls back on its own: while it stops
      // arriving, the capture below is what the session sees again.
      // Client colour beats a window grab: the grab is a compositor frame late,
      // which is invisible at 60 and two client frames at 120.  Abandon capture
      // the moment the client's own surface arrives.
      if (windowCapture && clientColour) {
         std::fputs("CAPTURE released: client colour live\n", log);
         std::fflush(log);
         windowCapture = false;
         colorFeedWanted = true;
      }
      // MV: colour and depth ride one control block.  When this fails the colour
      // is coming from the pass ring instead, and the two records have no shared
      // sequence to pair on - which is the drift.
      if (!preview) {
         static bool bridgeColourLogged = true;   // log the first state, even if absent
         if (clientColour != bridgeColourLogged) {
            bridgeColourLogged = clientColour;
            if (log) std::fprintf(log, "COLOUR bridge=%s\n", clientColour ? "live" : "absent");
         }
      }
      static bool clientColourLogged = false;
      if (clientColour != clientColourLogged) {
         clientColourLogged = clientColour;
         std::fprintf(log, "COLOUR source=%s\n", clientColour ? "client" : "window capture");
         std::fflush(log);
      }
      const bool hasColor = preview || clientColour || (colorFeedWanted && feed.color(color));
      if (renderer && colorFeedWanted && hasColor && renderingAdapter != color.frame.adapter) {
         ShowWindow(window, SW_HIDE);
         // The engine and menu hold the old device/swapchain and its cached
         // back-buffer views; shut them down before replacing the renderer.
         release_scene_textures();
         sceneLastServicedFrame = 0;
         feed.set_scene_ready(false);
         shutdown_engine();
         renderer.reset();
         copiedTime = 0;
         depthReady = false;
         importedColourValid = false;
         colourAwaitingImport = false;
      }
      if (!renderer && (hasColor || windowCapture)) {
         renderer = std::make_unique<OverlayRender>();
         underUiFn = nullptr;
         renderSceneFn = nullptr;
         sceneReadyFn = nullptr;
         cameraWantedFn = nullptr;
         setFrameCameraFn = nullptr;
         usesRayTraceMaskFn = nullptr;
         usesMotionFn = nullptr;
         setRayTraceTextureFn = nullptr;
         setRayTraceGiTextureFn = nullptr;
         cameraInvalidSent = false;
         const std::uint64_t adapter = preview || windowCapture ? 0 : color.frame.adapter;
         // Own engine in the overlay process: the add-on binds the depth the
         // renderer publishes through PrismShadeOverlayDepthView.
         const bool hostEngine = launch.mode == OverlayMode::Setup || (!preview && !check);
         if (hostEngine && !engineLoadTried) {
            engineLoadTried = true;
            HMODULE loaded = GetModuleHandleW(L"dxgi.dll");
            if (loaded != nullptr && GetProcAddress(loaded, "PrismShadeInitEngine") != nullptr) {
               engineModule = loaded;
               std::fputs("ENGINE overlay-process module=dxgi.dll\n", log);
            } else {
               wchar_t exePath[MAX_PATH]{};
               const DWORD exeLength = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
               if (exeLength > 0 && exeLength < MAX_PATH) {
                  std::filesystem::path beside(exePath);
                  beside.replace_filename(L"PrismShadeEngine.dll");
                  if (std::filesystem::exists(beside)) {
                     engineModule = LoadLibraryW(beside.c_str());
                     std::fprintf(log, "ENGINE overlay-process load=%u path=%ls err=%lu\n",
                        engineModule != nullptr ? 1U : 0U, beside.c_str(),
                        engineModule != nullptr ? 0UL : GetLastError());
                  } else {
                     std::fputs("ENGINE overlay-process: PrismShadeEngine.dll is not beside overlay.exe\n", log);
                  }
               }
            }
            std::fflush(log);
         }
         const bool bridgeAllow = hostEngine && !preview && !check && bridge_requested();
         // Keep WS_EX_LAYERED on by default so Windows' native cross-process
         // click-through (WS_EX_LAYERED | WS_EX_TRANSPARENT) works for raw
         // input, mouse capture, and camera drag. Set PRISMSHADE_BRIDGE_LAYERED=0
         // to opt into non-layered forwarded input for driver diagnostics.
         const bool bridgeLayered = [] {
            wchar_t value[16]{};
            const DWORD length = GetEnvironmentVariableW(L"PRISMSHADE_BRIDGE_LAYERED", value,
               static_cast<DWORD>(std::size(value)));
            return !(length == 1 && value[0] == L'0');
         }();
         if (bridgeAllow && !bridgeLayered) (void)set_overlay_layered(window, false);
         if (!renderer->initialize(window, adapter, bridgeAllow, frameGenMode) || (preview && !renderer->preview())) {
            std::fprintf(log, "ERROR D3D11 overlay initialization HRESULT=0x%08lx\n", static_cast<unsigned long>(renderer->last_result()));
            control.report(ControlStage::Failed, static_cast<DWORD>(renderer->last_result()));
            fatal = true;
            break;
         }
         bridgeWindowMode = bridgeAllow && !bridgeLayered && renderer->interop_active();
         if (!renderer->interop_active()) {
            if (bridgeAllow && !bridgeLayered) (void)set_overlay_layered(window, true);
            if (bridgeAllow && log) {
               std::fprintf(log, "BRIDGE fallback=d3d11 error=%s\n", renderer->bridge_error());
            }
         } else if (log) {
            UINT bridgeWidth = 0;
            UINT bridgeHeight = 0;
            renderer->present_size(bridgeWidth, bridgeHeight);
            const char *fgFallback = renderer->frame_gen_fallback_reason();
            std::fprintf(log, "BRIDGE active backend=%s mode=%s size=%ux%u layered=%u input=%s%s%s\n",
               renderer->presenter_backend(), framegen_mode_name(frameGenMode),
               bridgeWidth, bridgeHeight, bridgeLayered ? 1U : 0U,
               bridgeWindowMode ? "forwarded" : "layered",
               (fgFallback != nullptr && fgFallback[0] != '\0') ? " fg-fallback=" : "",
               (fgFallback != nullptr && fgFallback[0] != '\0') ? fgFallback : "");
         }
         if (hostEngine && engineModule != nullptr) {
            using InitFn = int (*)(void *, void *, void *);
            using InitWindowFn = int (*)(void *, void *, void *, unsigned, unsigned);
            using DrawFn = int (*)(void *, void *, void *, void *, unsigned long long);
            const auto init = reinterpret_cast<InitFn>(reinterpret_cast<void *>(
               GetProcAddress(engineModule, "PrismShadeInitEngine")));
            const auto init_window = reinterpret_cast<InitWindowFn>(reinterpret_cast<void *>(
               GetProcAddress(engineModule, "PrismShadeInitEngineEx")));
            const auto draw_frame = reinterpret_cast<DrawFn>(reinterpret_cast<void *>(
               GetProcAddress(engineModule, "PrismShadeDrawFrame")));
            using DrawToFn = int (*)(void *, void *, unsigned long long);
            const auto draw_frame_to = reinterpret_cast<DrawToFn>(reinterpret_cast<void *>(
               GetProcAddress(engineModule, "PrismShadeDrawFrameTo")));
            using UsesDepthFn = int (*)();
            const auto uses_depth = reinterpret_cast<UsesDepthFn>(reinterpret_cast<void *>(
               GetProcAddress(engineModule, "PrismShadeUsesDepth")));
            const bool engineSurfaceReady = renderer->interop_active()
               ? (init_window != nullptr) : (init != nullptr && draw_frame != nullptr);
            if (engineSurfaceReady) {
               int ready = 0;
               if (renderer->interop_active()) {
                  UINT engineWidth = 0;
                  UINT engineHeight = 0;
                  renderer->present_size(engineWidth, engineHeight);
                  ready = init_window(window, renderer->engine_device(), renderer->engine_context(),
                     engineWidth, engineHeight);
               } else {
                  ready = init(renderer->swapchain(), renderer->engine_device(), renderer->engine_context());
               }
               renderer->set_draw_frame(draw_frame);
               if (draw_frame_to != nullptr) {
                  renderer->set_draw_frame_to(draw_frame_to);
               }
               if (uses_depth != nullptr) {
                  renderer->set_uses_depth(uses_depth);
               }
               using MenuFn = void (*)(ID3D11Texture2D *);
               const auto draw_menu = reinterpret_cast<MenuFn>(reinterpret_cast<void *>(
                  GetProcAddress(engineModule, "PrismShadeDrawMenu")));
               if (draw_menu != nullptr) {
                  renderer->set_draw_menu(draw_menu);
               }
               using MenuHasContentFn = int (*)();
               const auto menu_has_content = reinterpret_cast<MenuHasContentFn>(reinterpret_cast<void *>(
                  GetProcAddress(engineModule, "PrismShadeHasMenuContent")));
               if (menu_has_content != nullptr) {
                  renderer->set_menu_has_content(menu_has_content);
               }
               using ReleaseFn = void (*)();
               const auto release_targets = reinterpret_cast<ReleaseFn>(reinterpret_cast<void *>(
                  GetProcAddress(engineModule, "PrismShadeReleaseTargets")));
               if (release_targets != nullptr) {
                  renderer->set_release_targets(release_targets);
               }
               // Optional: under-UI presentation follows the add-on preference.
               const auto under_ui = reinterpret_cast<UnderUiFn>(reinterpret_cast<void *>(
                  GetProcAddress(engineModule, "PrismShadeUnderUiEnabled")));
               if (under_ui != nullptr) {
                  underUiFn = under_ui;
               }
               const auto preset_path = reinterpret_cast<PresetPathFn>(reinterpret_cast<void *>(
                  GetProcAddress(engineModule, "PrismShadeActivePresetPath")));
               if (preset_path != nullptr) {
                  presetPathFn = preset_path;
               }
               const auto render_scene = reinterpret_cast<RenderSceneFn>(reinterpret_cast<void *>(
                  GetProcAddress(engineModule, "PrismShadeRenderScene")));
               if (render_scene != nullptr) {
                  renderSceneFn = render_scene;
               }
               const auto render_scene_ex = reinterpret_cast<RenderSceneExFn>(reinterpret_cast<void *>(
                  GetProcAddress(engineModule, "PrismShadeRenderSceneEx")));
               if (render_scene_ex != nullptr) {
                  renderSceneExFn = render_scene_ex;
               }
               const auto scene_ready = reinterpret_cast<SceneReadyFn>(reinterpret_cast<void *>(
                  GetProcAddress(engineModule, "PrismShadeSceneReady")));
               if (scene_ready != nullptr) {
                  sceneReadyFn = scene_ready;
               }
               const auto set_active = reinterpret_cast<SetUnderUiActiveFn>(reinterpret_cast<void *>(
                  GetProcAddress(engineModule, "PrismShadeSetUnderUiActive")));
               if (set_active != nullptr) {
                  setUnderUiActiveFn = set_active;
               }
               // Optional: camera consumers and the frame camera handoff.
               const auto camera_wanted = reinterpret_cast<CameraWantedFn>(reinterpret_cast<void *>(
                  GetProcAddress(engineModule, "PrismShadeCameraWanted")));
               if (camera_wanted != nullptr) {
                  cameraWantedFn = camera_wanted;
               }
               const auto set_frame_camera = reinterpret_cast<SetFrameCameraFn>(reinterpret_cast<void *>(
                  GetProcAddress(engineModule, "PrismShadeSetFrameCamera")));
               if (set_frame_camera != nullptr) {
                  setFrameCameraFn = set_frame_camera;
               }
               const auto uses_motion = reinterpret_cast<UsesMotionFn>(reinterpret_cast<void *>(
                  GetProcAddress(engineModule, "PrismShadeUsesMotion")));
               if (uses_motion != nullptr) {
                  usesMotionFn = uses_motion;
               }
               const auto uses_raytrace_mask = reinterpret_cast<UsesRayTraceFn>(reinterpret_cast<void *>(
                  GetProcAddress(engineModule, "PrismShadeUsesRayTraceMask")));
               if (uses_raytrace_mask != nullptr) {
                  usesRayTraceMaskFn = uses_raytrace_mask;
               } else {
                  const auto uses_raytrace = reinterpret_cast<UsesRayTraceFn>(reinterpret_cast<void *>(
                     GetProcAddress(engineModule, "PrismShadeUsesRayTrace")));
                  if (uses_raytrace != nullptr) usesRayTraceMaskFn = uses_raytrace;
               }
               const auto set_rt_tex = reinterpret_cast<SetRayTraceTextureFn>(reinterpret_cast<void *>(
                  GetProcAddress(engineModule, "PrismShadeSetRayTraceTexture")));
               if (set_rt_tex != nullptr) {
                  setRayTraceTextureFn = set_rt_tex;
               }
               const auto set_rt_gi_tex = reinterpret_cast<SetRayTraceTextureFn>(reinterpret_cast<void *>(
                  GetProcAddress(engineModule, "PrismShadeSetRayTraceGiTexture")));
               if (set_rt_gi_tex != nullptr) {
                  setRayTraceGiTextureFn = set_rt_gi_tex;
               }
               std::fprintf(log, "ENGINE init=%d draw-bound=%d menu-bound=%d release-bound=%d underui-bound=%d camera-bound=%d hwrt-bound=%d\n", ready,
                  draw_frame != nullptr ? 1 : 0, draw_menu != nullptr ? 1 : 0,
                  release_targets != nullptr ? 1 : 0, under_ui != nullptr ? 1 : 0,
                  camera_wanted != nullptr && set_frame_camera != nullptr ? 1 : 0,
                  usesRayTraceMaskFn != nullptr && setRayTraceTextureFn != nullptr ? 1 : 0);
            } else if (renderer->interop_active()) {
               std::fputs("ENGINE init: PrismShadeInitEngineEx missing for the bridge\n", log);
            } else {
               std::fputs("ENGINE init: PrismShadeInitEngine/PrismShadeDrawFrame missing\n", log);
            }
            std::fflush(log);
         }
         renderingAdapter = adapter;
         // The legacy 50/50 cross-fade uses the D3D11 bitblt swapchain's second
         // Present; the D3D12 bridge has one Present per frame, so keep the
         // legacy flag off there until a frame-generation backend drives it.
         const bool legacyFrameGeneration = frameGeneration && !renderer->interop_active();
         frameGenerationEnabled = legacyFrameGeneration;
         const bool motionVectorsEnabled = renderer->interop_active() && (frameGenRequested || mvDebug);
         renderer->set_motion_vectors_enabled(motionVectorsEnabled);
         renderer->set_mv_debug(mvDebug && renderer->interop_active());
         if (log) {
            std::fprintf(log, "START backend=d3d11 click-through=default frame-queue=%s\n",
               renderer->frame_latency_limited() ? "2" : "default");
            // One line to say which presentation shape this session uses: the
            // output height when upscaling, and whether an interpolated frame goes
            // out before each real one.
            if (outputHeight != 0 || frameGeneration) {
               std::fprintf(log, "OUTPUT upscale=%u framegen=%u\n", outputHeight, frameGeneration ? 1U : 0U);
            }
            if (renderer->interop_active()) {
               std::fprintf(log, "MOTIONVECTORS enabled=%u debug=%u\n",
                  motionVectorsEnabled ? 1U : 0U, mvDebug ? 1U : 0U);
            }
            renderer->set_frame_generation(legacyFrameGeneration);
            renderer->set_display_refresh(refresh_interval_seconds(window));
            std::fflush(log);
         }
         if (preview) ShowWindow(window, SW_SHOW);
         if (captureCheck) {
            passed = run_capture_check(window, *renderer, log);
            break;
         }
      }
      if (!renderer) {
         if (!windowState && log) {
            std::fputs("WINDOW hidden reason=waiting-for-color\n", log);
            std::fflush(log);
         }
         windowState = "waiting-for-color";
         control.report(ControlStage::WaitingColor);
         Sleep(10);
         continue;
      }
      // Under-UI presentation follows the add-on's preference through the
      // engine getter.  The feed writes the client's bridge word and polls the
      // stub's ack; only an acknowledged stub lets the overlay drop its own
      // chain, so an old or failing stub keeps the over-UI path.
      {
         const bool underUiRequested = underUiFn != nullptr && underUiFn() != 0;
         if (underUiRequested) {
            static ULONGLONG lookReadAt = 0;
            const ULONGLONG lookNow = GetTickCount64();
            if (lookReadAt == 0 || lookNow - lookReadAt >= 500) {
               lookReadAt = lookNow;
               wchar_t activePreset[::psbridge::kScenePresetPathChars]{};
               if (presetPathFn != nullptr) {
                  presetPathFn(activePreset, static_cast<int>(::psbridge::kScenePresetPathChars));
               }
               feed.set_under_ui_params(read_under_ui_params(activePreset));
            }
         }
         feed.set_under_ui(underUiRequested);
         const bool underUiEffective = feed.under_ui_active();
         if (!loggedUnderUi || underUiRequested != loggedUnderUiRequested
             || underUiEffective != loggedUnderUiEffective) {
            loggedUnderUi = true;
            loggedUnderUiRequested = underUiRequested;
            loggedUnderUiEffective = underUiEffective;
            if (log) {
               std::fprintf(log, "UNDERUI mode=%s requested=%u ack=%u\n",
                  underUiEffective ? "on" : "off", underUiRequested ? 1U : 0U,
                  underUiEffective ? 1U : 0U);
               std::fflush(log);
            }
         }
         // set_under_ui / setUnderUiActive are applied after sceneReady is
         // recomputed below, so a pass where the scene service cannot run does
         // not also skip the overlay chain (one ungraded frame per transition).

         // Measured camera first: the scene service below renders through the
         // engine runtime, and it must see this pass's camera, not last pass's.
         // The proxy says whether a camera consumer (follow-game-camera or
         // steady effects) is active, the feed requests it from the stub and
         // reads the published block, and the proxy hands it to the engine
         // runtime.  A stale or invalid block is sent as valid=0 so the runtime
         // drops the last camera instead of following a dead one.
         {
            // Frame generation / MV debug need the measured camera every frame
            // regardless of the menu's follow-camera and steady-effect prefs.
            const bool cameraWanted = (cameraWantedFn != nullptr && cameraWantedFn() != 0)
               || (renderer->interop_active() && (frameGenRequested || mvDebug || liveRayTracingEnabled
                  || liveUpscaleMode != UpscaleMode::Off));
            feed.set_camera_wanted(cameraWanted);
            float worldToView[12]{};
            float projectionX = 0.0f;
            float projectionY = 0.0f;
            float nearPlane = 0.0f;
            float verticalFov = 0.0f;
            float aspect = 0.0f;
            const bool cameraValid = cameraWanted
               && feed.camera(worldToView, &projectionX, &projectionY, &nearPlane, &verticalFov, &aspect);
            if (setFrameCameraFn != nullptr) {
               if (cameraValid) {
                  setFrameCameraFn(worldToView, projectionX, projectionY, nearPlane, verticalFov, aspect, 1);
                  cameraInvalidSent = false;
               } else if (!cameraInvalidSent) {
                  setFrameCameraFn(nullptr, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0);
                  cameraInvalidSent = true;
               }
            }
            if (renderer->interop_active()) {
               renderer->set_camera(worldToView, projectionX, projectionY, nearPlane, verticalFov, aspect,
                  cameraValid);
            }
         }

         // Cross-process under-UI scene service: the stub publishes shared
         // colour/depth textures and a request frame; this process opens them
         // on the engine device, runs the active chain, then reports done.
         OverlayFeed::SceneRequest request{};
         UINT swapWidth = 0;
         UINT swapHeight = 0;
         renderer->present_size(swapWidth, swapHeight);
         const bool requestLive = underUiRequested && renderSceneFn != nullptr
            && feed.scene_request(request) && request.frame != 0;
         // The runtime grades only a target of the size its library was loaded
         // for, which is this swap chain's size.  Claiming ready for anything
         // else made every scene render a silent no-op that never wrote done.
         bool requestSizeOk = true;
         if (requestLive) {
            requestSizeOk = request.width != 0 && request.height != 0
               && request.width == swapWidth && request.height == swapHeight;
            static bool sizeMismatchLogged = false;
            if (!requestSizeOk && !sizeMismatchLogged && log != nullptr) {
               sizeMismatchLogged = true;
               std::fprintf(log, "UNDERUI scene size mismatch request=%ux%u swap=%ux%u\n",
                  request.width, request.height, swapWidth, swapHeight);
               std::fflush(log);
            } else if (requestSizeOk) {
               sizeMismatchLogged = false;
            }
         }
         // Ready must go out before the stub sends its first request: the stub
         // only creates the shared textures and publishes a frame once ready is
         // set, so waiting for a request here deadlocks the handshake.  Use the
         // swap size for the engine check until a request arrives; a stale-size
         // request is skipped below (requestSizeOk), never allowed to lower
         // ready, or a resize/minimise would leave under-UI permanently off.
         // Under Performance mode, the FX runtime compiles and grades at 1/2
         // resolution (max(320, W/2) x max(180, H/2)) while the client's shared
         // scene target stays at full swapchain size (upscaled back before UI).
         const UINT expectedFxW = livePerformanceMode ? (std::max)(320u, swapWidth / 2u) : swapWidth;
         const UINT expectedFxH = livePerformanceMode ? (std::max)(180u, swapHeight / 2u) : swapHeight;
         const bool sceneReady = underUiRequested && renderSceneFn != nullptr
            && sceneReadyFn != nullptr && swapWidth != 0 && swapHeight != 0
            && sceneReadyFn(static_cast<int>(expectedFxW), static_cast<int>(expectedFxH)) != 0;
         feed.set_scene_ready(sceneReady);
         // Do not suppress the overlay's own chain while the scene request is
         // skipped (size mismatch): skipped service + skipped chain turns into
         // a frozen raw frame for as long as the mismatch lasts.
         const bool sceneUnderUi = feed.under_ui_active() && sceneReady && requestSizeOk;
         renderer->set_under_ui(sceneUnderUi);
         if (setUnderUiActiveFn != nullptr) {
            setUnderUiActiveFn(sceneUnderUi ? 1 : 0);
         }
         {
            static bool loggedSceneReady = false;
            static bool lastSceneReady = false;
            if (!loggedSceneReady || sceneReady != lastSceneReady) {
               loggedSceneReady = true;
               lastSceneReady = sceneReady;
               if (log != nullptr) {
                  std::fprintf(log, "UNDERUI scene ready=%u swap=%ux%u\n",
                     sceneReady ? 1U : 0U, swapWidth, swapHeight);
                  std::fflush(log);
               }
            }
            static bool loggedFirstRequest = false;
            if (requestLive && !loggedFirstRequest && log != nullptr) {
               loggedFirstRequest = true;
               std::fprintf(log, "UNDERUI scene first request frame=%llu size=%ux%u format=%u\n",
                  static_cast<unsigned long long>(request.frame),
                  request.width, request.height, request.format);
               std::fflush(log);
            }
         }
         if (sceneReady && requestSizeOk && request.frame != sceneLastServicedFrame
             && request.colourHandle != 0) {
            ID3D11Device *const device = renderer->engine_device();
            if (device != nullptr) {
               // NT handle values are reused across scene target recreations;
               // reopen when the request shape (including format) no longer
               // matches the cached surface, not only when the handle changes.
               bool reopenColour = request.colourHandle != sceneColourHandle
                  || sceneColourTexture == nullptr;
               if (!reopenColour && sceneColourTexture != nullptr) {
                  D3D11_TEXTURE2D_DESC existing{};
                  sceneColourTexture->GetDesc(&existing);
                  reopenColour = existing.Width != request.width || existing.Height != request.height
                     || (request.format != 0
                        && existing.Format != static_cast<DXGI_FORMAT>(request.format));
               }
               bool reopenedColour = false;
               if (reopenColour) {
                  if (renderer) renderer->invalidate_weather_views();
                  sceneColourMutex.Reset();
                  sceneColourSrv.Reset();
                  sceneColourTexture.Reset();
                  sceneColourHandle = 0;
                  Microsoft::WRL::ComPtr<ID3D11Texture2D> opened;
                  const HANDLE token = reinterpret_cast<HANDLE>(
                     static_cast<std::uintptr_t>(request.colourHandle));
                  if (SUCCEEDED(device->OpenSharedResource(token,
                         IID_PPV_ARGS(opened.GetAddressOf()))) && opened) {
                     // Validate the opened surface against the request: NT
                     // handle values are reused, so a stale texture could
                     // otherwise be graded for ever after a scene recreation.
                     D3D11_TEXTURE2D_DESC openedDesc{};
                     opened->GetDesc(&openedDesc);
                     Microsoft::WRL::ComPtr<IDXGIKeyedMutex> mutex;
                     Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
                     if (openedDesc.Width == request.width && openedDesc.Height == request.height
                         && (request.format == 0
                            || openedDesc.Format == static_cast<DXGI_FORMAT>(request.format))
                         && SUCCEEDED(opened.As(&mutex)) && mutex
                         && SUCCEEDED(device->CreateShaderResourceView(opened.Get(), nullptr, srv.GetAddressOf()))
                         && srv) {
                        sceneColourTexture = opened;
                        sceneColourSrv = srv;
                        sceneColourMutex = mutex;
                        sceneColourHandle = request.colourHandle;
                        reopenedColour = true;
                     } else if (log != nullptr) {
                        static bool loggedColourReject = false;
                        if (!loggedColourReject) {
                           loggedColourReject = true;
                           std::fprintf(log,
                              "UNDERUI scene colour rejected desc=%ux%u format=%u request=%ux%u format=%u\n",
                              openedDesc.Width, openedDesc.Height,
                              static_cast<unsigned>(openedDesc.Format), request.width, request.height,
                              request.format);
                           std::fflush(log);
                        }
                     }
                  } else if (log != nullptr) {
                     static bool loggedOpenFail = false;
                     if (!loggedOpenFail) {
                        loggedOpenFail = true;
                        std::fprintf(log, "UNDERUI scene colour open failed handle=0x%llx\n",
                           static_cast<unsigned long long>(request.colourHandle));
                        std::fflush(log);
                     }
                  }
               }
               if (reopenedColour) {
                  // The shared colour/depth pair is rebuilt together; drop the
                  // cached depth so a reused handle number cannot keep an old pair.
                  sceneDepthSrv.Reset();
                  sceneDepthTexture.Reset();
                  sceneDepthHandle = 0;
                  sceneDepthWidth = 0;
                  sceneDepthHeight = 0;
               }
               if (request.depthHandle != sceneDepthHandle
                   || (request.depthHandle != 0
                      && (sceneDepthTexture == nullptr || sceneDepthSrv == nullptr))) {
                  sceneDepthSrv.Reset();
                  sceneDepthTexture.Reset();
                  sceneDepthHandle = 0;
                  sceneDepthWidth = 0;
                  sceneDepthHeight = 0;
                  if (request.depthHandle != 0) {
                     Microsoft::WRL::ComPtr<ID3D11Texture2D> opened;
                     const HANDLE token = reinterpret_cast<HANDLE>(
                        static_cast<std::uintptr_t>(request.depthHandle));
                     if (SUCCEEDED(device->OpenSharedResource(token,
                            IID_PPV_ARGS(opened.GetAddressOf()))) && opened) {
                        D3D11_TEXTURE2D_DESC depthDesc{};
                        opened->GetDesc(&depthDesc);
                        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
                        D3D11_SHADER_RESOURCE_VIEW_DESC view{};
                        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                        view.Texture2D.MostDetailedMip = 0;
                        view.Texture2D.MipLevels = 1;
                        switch (depthDesc.Format) {
                           case DXGI_FORMAT_R32_TYPELESS:
                           case DXGI_FORMAT_D32_FLOAT:
                           case DXGI_FORMAT_R32_FLOAT:
                              view.Format = DXGI_FORMAT_R32_FLOAT;
                              break;
                           case DXGI_FORMAT_R24G8_TYPELESS:
                           case DXGI_FORMAT_D24_UNORM_S8_UINT:
                           case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
                              view.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                              break;
                           case DXGI_FORMAT_R32G8X24_TYPELESS:
                           case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
                           case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
                              view.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
                              break;
                           case DXGI_FORMAT_R16_TYPELESS:
                           case DXGI_FORMAT_D16_UNORM:
                              view.Format = DXGI_FORMAT_R16_UNORM;
                              break;
                           default:
                              view.Format = depthDesc.Format;
                              break;
                        }
                        device->CreateShaderResourceView(opened.Get(), &view, srv.GetAddressOf());
                        sceneDepthTexture = opened;
                        sceneDepthSrv = srv;
                        sceneDepthWidth = depthDesc.Width;
                        sceneDepthHeight = depthDesc.Height;
                        sceneDepthHandle = request.depthHandle;
                     }
                  }
               }
               if (sceneColourTexture != nullptr && sceneColourMutex != nullptr) {
                  const HRESULT acquired = sceneColourMutex->AcquireSync(0, 50);
                  // WAIT_ABANDONED: the last holder died; the surface is ours
                  // now and still has to be released.
                  if (acquired == S_OK || acquired == WAIT_ABANDONED) {
                     // The engine render allocates and can throw (bad_alloc
                     // during a reload); a key left held would stop the
                     // client's under-UI producer for the rest of the session.
                     struct ReleaseKey {
                        IDXGIKeyedMutex *mutex = nullptr;
                        ~ReleaseKey() { if (mutex != nullptr) mutex->ReleaseSync(0); }
                     } key{sceneColourMutex.Get()};
                     // The client's shared depth can be smaller than the
                     // composite (lower graphics quality / dynamic resolution).
                     // Resample it to the full composite size with the scene
                     // viewport rect before the engine samples it, exactly as
                     // the over-UI raw pass does.
                     ID3D11Texture2D *engineDepth = sceneDepthTexture.Get();
                     bool depthResampled = false;
                     if (sceneColourSrv != nullptr && sceneDepthSrv != nullptr
                         && sceneDepthWidth != 0 && sceneDepthHeight != 0) {
                        if (ID3D11Texture2D *resampled = renderer->resample_scene_depth(
                               sceneColourSrv.Get(), sceneDepthSrv.Get(),
                               sceneDepthWidth, sceneDepthHeight, request.rect)) {
                           engineDepth = resampled;
                           depthResampled = true;
                        }
                     }
                     // Camera motion vectors for this scene frame: always advance
                     // underUiCameraHistory_ on CPU so DLAA and DXR share the exact
                     // 0-lag matrices, and render underUiMvTexture_ on GPU ONLY when
                     // an enabled FX shader actually samples the MOTION semantic.
                     const bool motionTextureWanted = usesMotionFn != nullptr && usesMotionFn() != 0;
                     (void)renderer->prepare_under_ui_motion(request.frame, depthResampled, motionTextureWanted);
                     // Under-UI recording: capture the raw pre-UI composite and its
                     // exact 0-lag resampled depth BEFORE renderSceneFn grades it,
                     // then submit to the encoder after releasing the keyed mutex.
                     std::vector<std::uint8_t> underUiRecColour;
                     std::vector<float> underUiRecDepth;
                     UINT underUiRecW = 0;
                     UINT underUiRecH = 0;
                     bool haveUnderUiRec = false;
                     if (recorder.active() && engineDepth != nullptr) {
                        const ULONGLONG recInterval = recordFps >= 90 ? 8ULL : recordFps >= 45 ? 16ULL : 33ULL;
                        const ULONGLONG nowRec = GetTickCount64();
                        if (lastRecordedAt == 0 || nowRec - lastRecordedAt >= recInterval) {
                           if (renderer->read_frame_from(sceneColourTexture.Get(), engineDepth,
                                  underUiRecColour, underUiRecDepth, underUiRecW, underUiRecH)) {
                              lastRecordedAt = (lastRecordedAt == 0 || nowRec - lastRecordedAt > recInterval * 2)
                                 ? nowRec : (lastRecordedAt + recInterval);
                              haveUnderUiRec = true;
                           }
                        }
                     }
                     // Performance mode half-resolution Under-UI path: downsample
                     // the pre-UI 3D scene + depth to 1/2 resolution (4x fewer
                     // pixels) so Weather + all .fx shaders run at 1/2 res, then
                     // upscale back to crisp native resolution before Roblox UI.
                     ID3D11Texture2D *gradeColour = sceneColourTexture.Get();
                     ID3D11Texture2D *gradeDepth = engineDepth;
                     bool usingHalfRes = false;
                     if (livePerformanceMode) {
                        ID3D11Texture2D *halfColour = nullptr;
                        ID3D11Texture2D *halfDepth = nullptr;
                        if (renderer->prepare_under_ui_half_res(sceneColourTexture.Get(), engineDepth,
                               halfColour, halfDepth) && halfColour != nullptr) {
                           gradeColour = halfColour;
                           gradeDepth = halfDepth;
                           usingHalfRes = true;
                        }
                     }
                     // Native Weather & Custom Skybox Stage 1: only kicks in AFTER
                     // the FX chain has warmed up (12+ serviced frames) so startup
                     // shader compilation never freezes the overlay; HLSL compiles
                     // asynchronously on a background thread with 0ms render stall.
                     static std::uint64_t underUiFxWarmupFrames = 0;
                     const bool weatherReady = underUiFxWarmupFrames >= 12u;
                     renderer->set_weather_settings(liveWeatherSettings);
                     renderer->set_neural_settings(liveNeuralSettings);
                     const float weatherTimeSec = static_cast<float>((GetTickCount64() - started) * 0.001);
                     const bool weatherPreRan = weatherReady && renderer->run_under_ui_weather_pre(
                        gradeColour, gradeDepth, weatherTimeSec);
                     // Run NVIDIA DLSS/DLAA/FSR and/or Hardware DXR Ray Tracing on the
                     // pre-UI 3D scene BEFORE renderSceneFn and BEFORE Roblox draws its
                     // HUD so UI text stays razor-sharp. Hardware DXR never paints a
                     // standalone built-in RT shader onto the scene; it ONLY runs when
                     // Ray Tracing is enabled in Performance AND an installed FX shader
                     // consumes RAYTRACE (reflections) and/or RAYTRACE_GI (diffuse GI/AO).
                     bool hardwareRayTracingRan = false;
                     const std::uint32_t raytraceMask = usesRayTraceMaskFn != nullptr
                        ? static_cast<std::uint32_t>(usesRayTraceMaskFn()) & 3u : 0u;
                     const bool hardwareRayTracingWanted =
                        !livePerformanceMode && liveRayTracingEnabled && raytraceMask != 0u;
                     const bool upscaleWanted = liveUpscaleMode != UpscaleMode::Off && engineDepth != nullptr;
                     if (hardwareRayTracingWanted && renderer->raytracing_available()) {
                        float rtSettings[9]{};
                        rtSettings[0] = 1.0f;    // reflectionStrength
                        rtSettings[1] = 0.0f;    // roughness (zero-jitter mirror rays; installed FX apply their own blur)
                        rtSettings[2] = 12.0f;   // aoRadius
                        rtSettings[3] = 0.55f;   // aoStrength
                        rtSettings[4] = 0.30f;   // giStrength
                        rtSettings[5] = 0.85f;   // temporalBlend
                        rtSettings[6] = 1000.0f; // rayLength
                        rtSettings[7] = 2.0f;    // aoSamples
                        rtSettings[8] = liveRayTracingWorldCache ? 1.0f : 0.0f;
                        if (upscaleWanted) {
                           hardwareRayTracingRan = renderer->run_under_ui_dlaa_and_raytracing(
                              sceneColourTexture.Get(), request.frame, rtSettings,
                              nullptr, nullptr, raytraceMask);
                        } else {
                           hardwareRayTracingRan = renderer->run_under_ui_raytracing(
                              sceneColourTexture.Get(), request.frame, rtSettings, raytraceMask);
                        }
                     } else if (upscaleWanted && !usingHalfRes) {
                        (void)renderer->run_under_ui_dlaa(sceneColourTexture.Get(), request.frame);
                     }
                     lastHardwareRayTracingRan = hardwareRayTracingRan;
                     if (setRayTraceTextureFn != nullptr) {
                        setRayTraceTextureFn((hardwareRayTracingRan && (raytraceMask & 1u) != 0u)
                           ? renderer->under_ui_raytrace_texture() : nullptr);
                     }
                     if (setRayTraceGiTextureFn != nullptr) {
                        setRayTraceGiTextureFn((hardwareRayTracingRan && (raytraceMask & 2u) != 0u)
                           ? renderer->under_ui_raytrace_gi_texture() : nullptr);
                     }
                     {
                        static bool loggedInit = false;
                        static bool loggedWanted = false;
                        static std::uint32_t loggedMask = 0u;
                        if ((!loggedInit || loggedWanted != hardwareRayTracingWanted || loggedMask != raytraceMask) && log != nullptr) {
                           loggedInit = true;
                           loggedWanted = hardwareRayTracingWanted;
                           loggedMask = raytraceMask;
                           std::fprintf(log, "UNDERUI raytracing wanted=%d perf=%d mask=0x%x cache=%d available=%d status=%s ran=%d\n",
                              hardwareRayTracingWanted ? 1 : 0, liveRayTracingEnabled ? 1 : 0,
                              raytraceMask, liveRayTracingWorldCache ? 1 : 0,
                              renderer->raytracing_available() ? 1 : 0, renderer->raytracing_status(),
                              hardwareRayTracingRan ? 1 : 0);
                           std::fflush(log);
                        }
                     }
                     const bool neuralWanted = !livePerformanceMode && liveNeuralSettings.enabled != 0u
                        && renderer->neural_available();
                     bool neuralRan = false;
                     if (neuralWanted && liveNeuralSettings.stage == 1u) {
                        neuralRan = renderer->run_under_ui_neural(sceneColourTexture.Get(), request.frame);
                     }
                     const int rendered = renderSceneExFn != nullptr
                        ? renderSceneExFn(gradeColour, gradeDepth,
                             usingHalfRes ? nullptr : renderer->under_ui_motion_texture(),
                             static_cast<unsigned long long>(request.frame))
                        : renderSceneFn(gradeColour, gradeDepth,
                             static_cast<unsigned long long>(request.frame));
                     // Native Weather Stage 2: runs AFTER user .fx shaders (still
                     // under Roblox UI!) for depth-aware 3D snow/rain/sakura and
                     // volumetric sun bloom without smearing into SSR or covering UI.
                     if (rendered != 0) ++underUiFxWarmupFrames;
                     const bool weatherPostRan = weatherReady && renderer->run_under_ui_weather_post(
                        gradeColour, gradeDepth, weatherTimeSec);
                     if (usingHalfRes) {
                        (void)renderer->finish_under_ui_half_res(sceneColourTexture.Get(), !upscaleWanted);
                        if (upscaleWanted) {
                           (void)renderer->run_under_ui_dlaa(sceneColourTexture.Get(), request.frame);
                        }
                     }
                     if (neuralWanted && liveNeuralSettings.stage != 1u) {
                        neuralRan = renderer->run_under_ui_neural(sceneColourTexture.Get(), request.frame);
                     }
                     lastNeuralRan = neuralRan;
                     {
                        static bool loggedNeuralInit = false;
                        static std::uint32_t loggedNeuralEn = 0u;
                        static std::uint32_t loggedNeuralBackend = 0u;
                        static std::uint32_t loggedNeuralStyle = 0u;
                        if ((!loggedNeuralInit || loggedNeuralEn != liveNeuralSettings.enabled
                             || loggedNeuralBackend != liveNeuralSettings.backend_mode
                             || loggedNeuralStyle != liveNeuralSettings.style) && log != nullptr) {
                           loggedNeuralInit = true;
                           loggedNeuralEn = liveNeuralSettings.enabled;
                           loggedNeuralBackend = liveNeuralSettings.backend_mode;
                           loggedNeuralStyle = liveNeuralSettings.style;
                           std::fprintf(log, "UNDERUI neural enabled=%u backend=%u style=%u stage=%u ran=%d dlss5=%d work=%ux%u status=%s\n",
                              loggedNeuralEn, loggedNeuralBackend, loggedNeuralStyle, liveNeuralSettings.stage,
                              neuralRan ? 1 : 0, renderer->neural_dlss5_active() ? 1 : 0,
                              renderer->neural_working_width(), renderer->neural_working_height(),
                              renderer->neural_status());
                           std::fflush(log);
                        }
                     }
                     {
                        static bool loggedWeatherInit = false;
                        static std::uint32_t loggedWeatherEn = 0u;
                        static std::uint32_t loggedWeatherPreset = 0u;
                        static std::uint32_t loggedWeatherSky = 0u;
                        if ((!loggedWeatherInit || loggedWeatherEn != liveWeatherSettings.enabled
                             || loggedWeatherPreset != liveWeatherSettings.weather_preset
                             || loggedWeatherSky != liveWeatherSettings.skybox_mode) && log != nullptr) {
                           loggedWeatherInit = true;
                           loggedWeatherEn = liveWeatherSettings.enabled;
                           loggedWeatherPreset = liveWeatherSettings.weather_preset;
                           loggedWeatherSky = liveWeatherSettings.skybox_mode;
                           std::fprintf(log, "UNDERUI weather enabled=%u preset=%u sky=%u preRan=%d postRan=%d\n",
                              loggedWeatherEn, loggedWeatherPreset, loggedWeatherSky,
                              weatherPreRan ? 1 : 0, weatherPostRan ? 1 : 0);
                           std::fflush(log);
                        }
                     }
                     // Complete the request whatever rendered: the shared colour
                     // still holds the raw scene, so the stub's copy-back is
                     // correct and its wait never burns its whole budget.
                     // Release the key first: the stub acquires it the moment
                     // done is seen, and holding it past done made that acquire
                     // time out and paste the previous cached grade.
                     if (sceneColourMutex != nullptr) sceneColourMutex->ReleaseSync(0);
                     key.mutex = nullptr;
                     feed.set_scene_done(request.frame);
                     if (haveUnderUiRec) {
                        recorder.submit(underUiRecColour.data(), underUiRecW, underUiRecH,
                           underUiRecDepth.data(), underUiRecW, underUiRecH);
                     }
                     sceneLastServicedFrame = request.frame;
                     static bool loggedFirstService = false;
                     if (!loggedFirstService && log != nullptr) {
                        loggedFirstService = true;
                        std::fprintf(log, "UNDERUI scene first serviced frame=%llu rendered=%d\n",
                           static_cast<unsigned long long>(request.frame), rendered);
                        std::fflush(log);
                     }
                     (void)rendered;
                  } else if (log != nullptr) {
                     static bool loggedAcquireFail = false;
                     if (!loggedAcquireFail) {
                        loggedAcquireFail = true;
                        std::fprintf(log, "UNDERUI scene key acquire failed HRESULT=0x%08lx frame=%llu\n",
                           static_cast<unsigned long>(acquired),
                           static_cast<unsigned long long>(request.frame));
                        std::fflush(log);
                     }
                  }
               }
            }
            // A request that could not be opened or acquired stays
            // unserviced and is retried on the next loop pass instead of being
            // marked serviced with no done word (which wedged the stub).
         } else if (!sceneReady) {
            release_scene_textures();
            sceneLastServicedFrame = 0;
         }
      }
      const auto previousIndex = renderer->copied_index();
      bool freshFrame = false;
      if (windowCapture) {
         targetPoll.poll(targetPid, GetTickCount64());
         HWND liveTarget = targetPoll.window;
         // The fallbacks enumerate too, so they run only on the same slow cadence
         // as process_window itself.
         if (targetPoll.refreshed) {
            // Joining a place starts a fresh client process on this build, so the tracked pid
            // dies and process_window answers null for ever.  Adopt the new client
            // instead of collapsing to bounds 0,0,0,0 and staying black.
            if (liveTarget == nullptr) {
               // Same client, new window: a mode switch or device reset rebuilds it,
               // and the rebuilt window can be missed by both the visible-window rule
               // and the image name.  The pid is still the best evidence, so try it
               // before assuming the process is gone.  The 16:16 run answered null
               // here for the whole session and left the panel at 0,0,0,0.
               liveTarget = window_for_pid_any(targetPid);
               if (liveTarget != nullptr) {
                  std::fprintf(log, "TARGET rewound pid=%lu window=%p\n", targetPid,
                     static_cast<void *>(liveTarget));
                  std::fflush(log);
                  targetWindow = liveTarget;
               }
            }
            if (liveTarget == nullptr) {
               DWORD adopted = 0;
               const HWND other = any_client_window(&adopted);
               if (other != nullptr && adopted != 0) {
                  std::fprintf(log, "TARGET retarget old=%lu new=%lu window=%p\n",
                     targetPid, adopted, static_cast<void *>(other));
                  std::fflush(log);
                  targetPid = adopted;
                  targetWindow = other;
                  liveTarget = other;
               }
            }
            // The window the session was started on can stop being reported by
            // process_window during a fullscreen or device transition while the pid is
            // untouched.  Keep using it if Windows still says it belongs to this client:
            // the 18:15 run lost its window at 5.2 s, went to bounds 0,0,0,0, and never
            // came back even though the client lived another 50 s.
            if (liveTarget == nullptr && targetWindow != nullptr && IsWindow(targetWindow)) {
               DWORD owner = 0;
               GetWindowThreadProcessId(targetWindow, &owner);
               if (owner == targetPid) {
                  liveTarget = targetWindow;
                  std::fprintf(log, "TARGET kept last window pid=%lu window=%p\n", targetPid,
                     static_cast<void *>(liveTarget));
                  std::fflush(log);
               }
            }
            if (liveTarget == nullptr) {
               static ULONGLONG noWindowLoggedAt = 0;
               const ULONGLONG nowTick = GetTickCount64();
               if (nowTick - noWindowLoggedAt > 2000) {
                  noWindowLoggedAt = nowTick;
                  std::fprintf(log, "TARGET no-window pid=%lu capture-idle\n", targetPid);
                  std::fflush(log);
               }
            }
            targetPoll.window = liveTarget;
            targetPoll.pid = targetPid;
         }
         const bool targetChanged = capture.active() && capture.window() != liveTarget;
         if (targetChanged) { capture.stop(); std::fputs("CAPTURE stopped: target window changed\n", log); }
         // Give the depth host + colour ring time to arm on startup so WGC does
         // not run (and flash its capture border) when client colour is coming.
         const bool captureGraceOver = GetTickCount64() - started >= 8000;
         const bool startable = !capture.active() && liveTarget != nullptr && !IsIconic(liveTarget)
            && !clientColour && captureGraceOver;
         if (startable) {
            if (capture.start(liveTarget, renderer->device())) {
               std::fprintf(log, "CAPTURE started backend=%s window=%p cursor-excluded=%u border-removed=%u interval-lowered=%u frame-event=%u\n",
                  capture.name(), static_cast<void *>(liveTarget), capture.cursor_excluded() ? 1U : 0U, capture.border_removed() ? 1U : 0U,
                  capture.interval_lowered() ? 1U : 0U, capture.frame_event_registered() ? 1U : 0U);
               loggedCaptureResult = S_OK;
            } else if (capture.last_result() != loggedCaptureResult) {
               loggedCaptureResult = capture.last_result();
               std::fprintf(log, "CAPTURE start failed HRESULT=0x%08lx\n", static_cast<unsigned long>(loggedCaptureResult));
            }
         }
         Microsoft::WRL::ComPtr<ID3D11Texture2D> frame;
         UINT frameWidth = 0;
         UINT frameHeight = 0;
         const unsigned long long framesBefore = capture.frames();
         if (capture.active() && capture.next_frame(frame, frameWidth, frameHeight)) {
            CaptureRegion region;
            // A desktop frame arrives already cut to the client area.
            const bool regionKnown = capture.frame_is_client_area() ? client_area_region(frameWidth, frameHeight, region)
               : capture_region(liveTarget, frameWidth, frameHeight, region);
            if (regionKnown && renderer->import_capture(frame.Get(), region.left, region.top, region.width, region.height)) {
               copiedTime = GetTickCount64();
               importedColourValid = false;
               colourAwaitingImport = false;
               // Frames dropped for a newer one still count as the game's.
               counters.captured_frames += capture.frames() - framesBefore;
               freshFrame = true;
               gameFramePending = true;
               // A shape that changed and changed back is a transition, not a new
               // shape; the debounce state lives here so both branches see it.
               static CaptureRegion pendingRegion{};
               static ULONGLONG pendingSince = 0;

               if (!haveActiveRegion) {
                  activeRegion = region;
                  haveActiveRegion = true;
                  if (firstImportAt == 0) firstImportAt = GetTickCount64();
               } else if (region.left != activeRegion.left || region.top != activeRegion.top
                  || region.width != activeRegion.width || region.height != activeRegion.height) {
                  // The client's shape changed. Fullscreen transitions (F11) pass
                  // through several shapes in a few frames, and restarting the
                  // capture on each one left it thrashing: black frames, a stale
                  // menu, then a capture that finally settled. Only a shape that
                  // holds for 300 ms is a new shape; anything shorter is the
                  // transition talking.
                  const ULONGLONG regionNow = GetTickCount64();
                  const bool samePending = pendingSince != 0 && pendingRegion.left == region.left
                     && pendingRegion.top == region.top && pendingRegion.width == region.width
                     && pendingRegion.height == region.height;

                  if (!samePending) {
                     pendingRegion = region;
                     pendingSince = regionNow;
                  } else if (regionNow - pendingSince >= 300) {
                     pendingSince = 0;
                     std::fprintf(log, "CAPTURE reanchor frame=%ux%u client=%u,%u,%ux%u\n", frameWidth, frameHeight,
                        region.left, region.top, region.width, region.height);
                     std::fflush(log);
                     capture.stop();
                     activeRegion = region;
                     haveActiveRegion = false;
                  }
               } else {
                  // Back to the shape the capture was anchored to.
                  pendingSince = 0;
               }
               const bool regionChanged = region.left != loggedRegion.left || region.top != loggedRegion.top
                  || region.width != loggedRegion.width || region.height != loggedRegion.height;
               // One deliberate re-anchor shortly after the first frame. A client
               // that starts windowed and settles into its final shape leaves the
               // first capture anchored to the window it had at start-up - the
               // shifted image that pressing F11 twice used to shake loose.
               if (!reanchored && firstImportAt != 0 && GetTickCount64() - firstImportAt > 1500) {
                  reanchored = true;
                  std::fputs("CAPTURE reanchor after start-up settle\n", log);
                  std::fflush(log);
                  capture.stop();
                  haveActiveRegion = false;
               }
               if (regionChanged) {
                  std::fprintf(log, "CAPTURE frame=%ux%u client=%u,%u,%ux%u\n", frameWidth, frameHeight, region.left, region.top, region.width, region.height);
                  std::fflush(log);
                  loggedRegion = region;
               }
            }
         } else if (capture.active() && capture.last_result() != S_OK && capture.last_result() != loggedCaptureResult) {
            loggedCaptureResult = capture.last_result();
            std::fprintf(log, "CAPTURE frame failed HRESULT=0x%08lx\n", static_cast<unsigned long>(loggedCaptureResult));
         }
      }
      // A live client colour makes the capture redundant: stop it so the session
      // stops paying for WGC, the import and the extra copy.  `startable` above
      // refuses to bring it back while the client's frame keeps arriving.
      if (clientColour && capture.active()) {
         capture.stop();
         std::fputs("CAPTURE paused: client colour is live\n", log);
         std::fflush(log);
      }
      // Exclude the overlay only while desktop duplication is reading the whole
      // screen. Window capture (WGC CreateForWindow) captures only the target
      // HWND, so excluding the overlay there is unnecessary and hides shaders
      // and the menu from remote desktops (Sunshine/Moonlight, DCV) and OBS.
      set_capture_exclusion(capture.needs_overlay_exclusion());
      if ((colorFeedWanted || clientColour) && hasColor) {
         if (clientColour) {
            // Always take the newest published client frame (dropping any
            // superseded older frames in the ring) so high-FPS Roblox + Frame
            // Generation never builds an 8-frame FIFO lag backlog, desyncs the
            // live camera from stale pixels, or collides with ring wraparound.
            // If a prior slot was busy and a newer frame arrived, supersede it.
            if (!colourTakenThisPass && (!colourAwaitingImport || feed.bridge_color_pending())) {
               ColorFrame queued{};
               if (feed.take_latest_bridge_color(queued)) {
                  color = queued;
                  colourTakenThisPass = true;
                  colourAwaitingImport = true;
               }
            }
         } else {
            colourAwaitingImport = false;
         }
         // With the bridge drained FIFO, an idle pass has no new frame to
         // import: skip the whole import path instead of dedup-counting the
         // last frame again and re-checking its constructor state.
         const bool colourToImport = !clientColour || colourTakenThisPass || colourAwaitingImport;
         const bool sameColour = colourToImport && importedColourValid
            && renderer->copied_index() == color.frame.index
            && color.frame.index == importedColourIndex
            && color.frame.session == importedColourSession
            && color.frame.generation == importedColourGeneration
            && color.frame.colorHandle == importedColourHandle;
         bool imported = false;
         if (!colourToImport) {
            // Nothing fresh from the bridge; keep the last imported frame.
         } else if (sameColour) {
            ++clientImportsSkipped;
            colourAwaitingImport = false;
         } else {
            const std::uint64_t busyBefore = renderer->import_busy();
            LARGE_INTEGER importStart{};
            LARGE_INTEGER importEnd{};
            QueryPerformanceCounter(&importStart);
            imported = renderer->import_color(color);
            QueryPerformanceCounter(&importEnd);
            {
               static double importMsTotal = 0.0;
               static unsigned importCount = 0;
               const double frequency = qpc_frequency();
               importMsTotal += static_cast<double>(importEnd.QuadPart - importStart.QuadPart)
                  * 1000.0 / frequency;
               ++importCount;
               static ULONGLONG importLoggedAt = 0;
               const ULONGLONG importNow = GetTickCount64();
               if (importLoggedAt == 0) importLoggedAt = importNow;
               if (importNow - importLoggedAt >= 1000 && importCount != 0) {
                  std::fprintf(log, "IMPORTMS ms=%.2f n=%u\n", importMsTotal / importCount, importCount);
                  std::fflush(log);
                  importLoggedAt = importNow;
                  importMsTotal = 0.0;
                  importCount = 0;
               }
            }
            if (imported) {
               importedColourValid = true;
               importedColourIndex = color.frame.index;
               importedColourSession = color.frame.session;
               importedColourGeneration = color.frame.generation;
               importedColourHandle = color.frame.colorHandle;
               colourAwaitingImport = false;
            } else if (clientColour && renderer->import_busy() > busyBefore
               && color_fresh(color, GetTickCount64(), 1000)) {
               // Keep this frame pending and retry it on the next pass.
            } else {
               colourAwaitingImport = false;
            }
            if (!imported && renderer->last_result() != loggedImportResult) {
               loggedImportResult = renderer->last_result();
               std::fprintf(log, "COLOR import failed HRESULT=0x%08lx\n", static_cast<unsigned long>(loggedImportResult));
            }
         }
         if (imported && renderer->copied_index() != previousIndex) {
            copiedTime = color.capturedMilliseconds;
            ++counters.captured_frames;
            freshFrame = true;
            gameFramePending = true;
            if (clientColour) {
               ++clientFramesImported;
               if (clientFrameBaselineValid && color.frame.index > clientLastFrame + 1) {
                  clientFramesMissing += color.frame.index - clientLastFrame - 1;
               }
               clientLastFrame = color.frame.index;
               clientFrameBaselineValid = true;
            }
            if (check && !colorControl) colorControl = renderer->check_color();
         }
      }
      if (feedWanted && feed.depth(depth, pixels)) {
         depthPacketSeen = true;
         if (check && depth.reason == DepthReason::Candidate && depth.width == 640 && depth.height == 360) {
            depthControl = std::fabs(pixels[180U * 640U + 160U] - 0.2F) < 0.005F
               && std::fabs(pixels[180U * 640U + 480U] - 0.8F) < 0.005F;
         }
         if (depth.reason == DepthReason::SharedDepth) {
            // Real depth: the game's own surface, opened here and sampled
            // straight off the GPU.  Nothing reconstructed, nothing uploaded.
            depthReady = renderer->adopt_shared_depth(depth);
            const bool sharedLive = renderer->shared_depth_live();
            const char *shared = sharedLive ? "shared" : "rejected";
            const long sharedError = renderer->shared_error();
            if (log) {
               const ULONGLONG sourceNow = GetTickCount64();
               const bool sourceChanged = !depthSourceLogged
                  || sharedLive != loggedDepthSourceShared
                  || sharedError != loggedDepthSourceError
                  || depth.width != loggedDepthSourceWidth
                  || depth.height != loggedDepthSourceHeight;
               const bool handleChanged = sharedDepthLogged != depth.drawVertices;
               if (sourceChanged || (handleChanged && sourceNow - depthSourceLoggedAt >= 1000)) {
                  sharedDepthLogged = depth.drawVertices;
                  loggedDepthSourceShared = sharedLive;
                  loggedDepthSourceError = sharedError;
                  loggedDepthSourceWidth = depth.width;
                  loggedDepthSourceHeight = depth.height;
                  depthSourceLogged = true;
                  depthSourceLoggedAt = sourceNow;
                  std::fprintf(log, "DEPTH source=%s handle=%llu size=%ux%u error=0x%08lx\n", shared,
                     static_cast<unsigned long long>(depth.drawVertices), depth.width, depth.height,
                     static_cast<unsigned long>(sharedError));
                  std::fflush(log);
               }
            }
         } else if (depth.reason == DepthReason::DepthBytes) {
            depthReady = renderer->upload_depth(depth, pixels);
         } else {
            // A reconstructed frame is not depth.  Dropping it here means a stale
            // host cannot put an invented surface on the effects after a real take.
            if (log && depth.reason == DepthReason::Candidate)
               std::fprintf(log, "DEPTH dropped=external frame=%llu\n",
                  static_cast<unsigned long long>(depth.frame));
         }
         if (log) {
            // `age` is how long ago the depth take was stamped when this pass
            // drew it. A steady small age means the producer is keeping up and a
            // lag is coming from the capture side; a large or growing age means
            // the producer itself is behind.
            const ULONGLONG nowTick = GetTickCount64();
            const unsigned long long depthAge = nowTick >= depth.capturedMilliseconds
               ? static_cast<unsigned long long>(nowTick - depth.capturedMilliseconds) : 0ULL;
            const bool validated = depthReady && renderer->depth_validated();
            const bool sharedLive = renderer->shared_depth_live();
            const unsigned depthReasonValue = static_cast<unsigned>(depth.reason);
            const bool depthStateChanged = !depthStatusLogged
               || depthReasonValue != loggedDepthReason
               || depth.width != loggedDepthWidth
               || depth.height != loggedDepthHeight
               || depthReady != loggedDepthReady
               || validated != loggedDepthValidated
               || sharedLive != loggedDepthShared;
            if (depthStateChanged || nowTick - depthStatusLoggedAt >= 1000) {
               loggedDepthReason = depthReasonValue;
               loggedDepthWidth = depth.width;
               loggedDepthHeight = depth.height;
               loggedDepthReady = depthReady;
               loggedDepthValidated = validated;
               loggedDepthShared = sharedLive;
               depthStatusLogged = true;
               depthStatusLoggedAt = nowTick;
               const char *depthStatusFormat = MS_STR(0x0304,
                  "DEPTH status=%u reason=%s frame=%llu colour-frame=%llu size=%ux%u uploaded=%u validated=%u shared=%u age=%llums\n");
               std::fprintf(log, depthStatusFormat,
                  static_cast<unsigned int>(depth.reason), depth_reason(depth.reason),
                  static_cast<unsigned long long>(depth.frame),
                  static_cast<unsigned long long>(color.frame.index),
                  depth.width, depth.height, depthReady ? 1U : 0U,
                  validated ? 1U : 0U, sharedLive ? 1U : 0U, depthAge);
               std::fflush(log);
            }
            // The colour copy's own outcome word, once a second: 1 no swapchain,
            // 2 no context, 3 GetBuffer, 4 format, 5 ring, 6 key, 9 copied, 7 published.
            static ULONGLONG colourResultLoggedAt = 0;
            if (nowTick - colourResultLoggedAt >= 1000) {
               colourResultLoggedAt = nowTick;
               std::fprintf(log, "COLOUR result=%llu\n",
                  static_cast<unsigned long long>(feed.colour_result()));
               std::fflush(log);
            }
         }
         if (check && colorControl && depthControl && depthRenderControl
            && depth.reason == DepthReason::NoCandidate) { passed = true; break; }
      }
      const ULONGLONG now = GetTickCount64();
      const bool capturedColor = windowCapture && copiedTime != 0 && now >= copiedTime && now - copiedTime <= 1000;
      // The client's own frame is fresh only once it has been imported here:
      // `copiedTime` is that proof, so a handle that opens but never copies does
      // not hold the window up.
      const bool clientColourFresh = clientColour && copiedTime != 0
         && now >= copiedTime && now - copiedTime <= 1000;
      const bool currentColor = preview || capturedColor || clientColourFresh
         || (colorFeedWanted && hasColor && now >= copiedTime && now - copiedTime <= 1000);
      // Client colour carries its paired depth and uses the same 1s freshness
      // window, so a loading hitch does not flip depth to unavailable for 250ms.
      const bool depthFresh = depthReady && now >= depth.capturedMilliseconds
         && now - depth.capturedMilliseconds <= 250;
      const bool currentDepth = preview || (clientColour ? clientColourFresh : depthFresh);
      RECT targetBounds{};
      bool showGame = false;
      bool menuOpen = false;
      if (preview) {
         sceneDepthStatus = OverlayDepthStatus::preview;
         RECT rect{};
         GetClientRect(window, &rect);
         if (rect.right > 0 && rect.bottom > 0) renderer->resize(static_cast<UINT>(rect.right), static_cast<UINT>(rect.bottom));
      } else {
         const HWND previousTarget = targetWindow;
         targetWindow = targetPoll.poll(targetPid, now);
         menuOpen = menuSeenAt != 0 && now - menuSeenAt < 1500;
         // While the menu is being edited keep a still-valid target window even
         // if one enumeration comes back empty during a display transition.
         if (targetPoll.refreshed && targetWindow == nullptr && (editing || menuOpen)
            && previousTarget != nullptr && IsWindow(previousTarget)) {
            DWORD owner = 0;
            GetWindowThreadProcessId(previousTarget, &owner);
            if (owner == targetPid) {
               targetWindow = previousTarget;
               targetPoll.window = targetWindow;
            }
         }
         const bool refreshDue = targetWindow && now - refreshCheckedAt >= kRefreshCheckMilliseconds;
         if (refreshDue) {
            refreshCheckedAt = now;
            const double interval = refresh_interval_seconds(targetWindow);
            pacer.set_refresh_interval(interval);
            if (renderer) renderer->set_display_refresh(interval);
            const bool intervalChanged = std::fabs(interval - loggedRefreshInterval) > 1e-6;
            if (intervalChanged) {
               loggedRefreshInterval = interval;
               std::fprintf(log, "PACING refresh=%.0fHz\n", 1.0 / interval);
               std::fflush(log);
            }
         }
         const HWND foregroundWindow = GetForegroundWindow();
         DWORD foreground = 0;
         GetWindowThreadProcessId(foregroundWindow, &foreground);
         const bool ownsForeground = foreground == targetPid || (editing && foreground == GetCurrentProcessId());
         // A foreground window the person cannot see is not an app they
         // switched to, so the overlay keeps the state it had.
         const bool unseenForeground = !ownsForeground && !window_shown_to_user(foregroundWindow);
         if (unseenForeground && foreground != loggedCloakedPid) {
            loggedCloakedPid = foreground;
            std::fprintf(log, "FOREGROUND t=%llums ignored: not shown to the person\n",
               static_cast<unsigned long long>(now - started));
            log_foreground(log, foregroundWindow, foreground, now - started);
            std::fflush(log);
         }
         const bool focused = ownsForeground || unseenForeground;
         if (focused) inactiveSince = 0;
         else if (inactiveSince == 0) inactiveSince = now;
         // While the add-on says its menu is on screen, the overlay stays up even
         // when something else takes the foreground - a screenshot tool, Explorer,
         // a browser. Before this, opening anything to capture or report the menu
         // made the menu disappear, which is why it could never be photographed.
         const bool frameReady = currentColor && (windowCapture || clientColourFresh || currentDepth);
         const bool targetReady = target_client_bounds(targetWindow, targetBounds);
         // Detailed overlay-side depth status for the menu: tells the person
         // whether the window is missing, the host never delivered a surface,
         // the shared handle was rejected, the format is unsupported, the feed
         // is stale, or Roblox simply is not rendering 3D depth yet.
         {
            const bool sharedLive = renderer->shared_depth_live();
            const bool sharedRejected = !sharedLive && renderer->shared_error() != 0;
            const bool unsupportedFormat = depthPacketSeen
               && (depth.reason == DepthReason::UnsupportedFormat || depth.reason == DepthReason::Multisample);
            const bool stopped = depthPacketSeen
               && (depth.reason == DepthReason::Stopped || depth.reason == DepthReason::ReadbackFailed);
            const bool waitingScene = depthPacketSeen
               && (depth.reason == DepthReason::NoCandidate || depth.reason == DepthReason::ReadbackPending);
            sceneDepthStatus = overlay_depth_detail(false, targetReady, currentDepth && depthReady,
               renderer->depth_validated() || sharedLive, sharedLive, sharedRejected,
               unsupportedFormat, stopped, waitingScene, now - started > 4000);
         }
         // A screenshot tool, the Game Bar or OBS takes the foreground; hiding on
         // that made the overlay impossible to photograph.  The overlay is owned
         // by the game window, so while the game is still shown it stays above
         // the game and below whatever took focus - nothing to hide from.
         const bool gameShown = !focused && !menuOpen && targetReady && window_shown_to_user(targetWindow);
         const bool active = focused || menuOpen || gameShown
            || now - inactiveSince < inactiveGraceMilliseconds;
         // Own the overlay to the game window: the window manager keeps an owned
         // window directly above its owner without the topmost band the NVIDIA
         // overlay lives in. Re-owns only when the target changes.
         static HWND overlayOwner = nullptr;
         if (targetReady && targetWindow != overlayOwner) {
            overlayOwner = targetWindow;
            SetWindowLongPtrW(window, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(targetWindow));
         }
         // Output scaling renders above the window's size and lets Present bring
         // it down, so the window stays exactly over the game and only the swap
         // chain grows.
         // A depth session that never receives a shared surface has exactly one
         // useful fact: the client never published one. Say it once, with what it
         // depends on, instead of leaving the log with nothing but withheld lines.
         if (log != nullptr && !preview && !depthNoticeLogged && GetTickCount64() - started > 4000
            && !renderer->shared_depth_live()) {
            depthNoticeLogged = true;
            std::fprintf(log, "DEPTH none: no shared client surface after 4s; depth-reading effects will not run. "
                              "The client must be Direct3D 11 and its shared handle must open on this adapter.\n");
            std::fflush(log);
         }
         const char *state = !currentColor ? "color-unavailable-or-stale"
            : !currentDepth ? "depth-unavailable-or-stale"
            : !targetReady ? "target-unavailable-or-minimized"
            : !active && !check ? "game-inactive" : "ready";
         const bool stateChanged = !windowState || std::strcmp(state, windowState) != 0;
         const bool boundsChangedForLog = !EqualRect(&targetBounds, &loggedBounds);
         if (log && (stateChanged || boundsChangedForLog)) {
            std::fprintf(log, "WINDOW t=%llums state=%s input=%s bounds=%ld,%ld,%ld,%ld\n",
               static_cast<unsigned long long>(now - started), state, editing ? "editing" : "click-through",
               targetBounds.left, targetBounds.top, targetBounds.right, targetBounds.bottom);
            const bool becameInactive = stateChanged && std::strcmp(state, "game-inactive") == 0;
            if (becameInactive) log_foreground(log, foregroundWindow, foreground, now - started);
            std::fflush(log);
         }
         windowState = state;
         loggedBounds = targetBounds;
         if (!frameReady || !targetReady || (!active && !check)) {
            // Name the reason once per transition: a screenshot that loses the
            // overlay has to say which of the three conditions fired.
            if (!hideLogged && log != nullptr) {
               hideLogged = true;
               std::fprintf(log, "HIDE t=%llums frame=%u target=%u active=%u shown=%u iconic=%u\n",
                  static_cast<unsigned long long>(now - started), frameReady ? 1U : 0U,
                  targetReady ? 1U : 0U, active ? 1U : 0U,
                  window_shown_to_user(targetWindow) ? 1U : 0U, IsIconic(targetWindow) ? 1U : 0U);
               std::fflush(log);
            }
            ShowWindow(window, SW_HIDE);
            lastAlignedShown = false;
            // The person's choice outlives the hide; only the window styles change.
            if (editing && set_overlay_editing(window, false)) editing = false;
         } else {
            hideLogged = false;
            const auto width = static_cast<UINT>(targetBounds.right - targetBounds.left);
            const auto height = static_cast<UINT>(targetBounds.bottom - targetBounds.top);
            RECT previous{};
            const bool previousBoundsValid = GetWindowRect(window, &previous) != FALSE;
            const bool sizeChanged = !previousBoundsValid || previous.right - previous.left != static_cast<LONG>(width)
               || previous.bottom - previous.top != static_cast<LONG>(height);
            if (sizeChanged) ShowWindow(window, SW_HIDE);
            const bool windowVisible = IsWindowVisible(window) != FALSE;
            const bool alignmentNeeded = !haveAlignedBounds || !lastAlignedShown || !windowVisible
               || !EqualRect(&lastAlignedBounds, &targetBounds) || overlayAlignmentDirty;
            if (alignmentNeeded) {
               if (!align_overlay_window(window, targetBounds, false)) {
                  std::fprintf(log, "ERROR window alignment error=%lu\n", GetLastError()); control.report(ControlStage::Failed, GetLastError()); fatal = true; break;
               }
               lastAlignedBounds = targetBounds;
               haveAlignedBounds = true;
               lastAlignedShown = IsWindowVisible(window) != FALSE;
               overlayAlignmentDirty = false;
            }
            if (!renderer->resize(width, height, outputHeight)) {
               std::fprintf(log, "ERROR swapchain resize HRESULT=0x%08lx\n", static_cast<unsigned long>(renderer->last_result()));
               control.report(ControlStage::Failed, static_cast<DWORD>(renderer->last_result())); fatal = true; break;
            }
            // PrismShade draws in swap-chain pixels. The swap chain now stays at the
            // window's own size, so this is normally 1 and the env var is cleared;
            // derive it from the actual chain size in case that ever changes.
            {
               UINT presentWidth = 0;
               UINT presentHeight = 0;
               renderer->present_size(presentWidth, presentHeight);
               char ratio[32]{};
               if (presentHeight > height && height != 0) {
                  _snprintf_s(ratio, sizeof(ratio), _TRUNCATE, "%.6f",
                     static_cast<double>(presentHeight) / static_cast<double>(height));
               }
               if (!uiScaleInitialized || std::strcmp(ratio, uiScaleValue) != 0) {
                  SetEnvironmentVariableA("PRISMSHADE_UI_SCALE", ratio[0] != '\0' ? ratio : nullptr);
                  std::memcpy(uiScaleValue, ratio, sizeof(uiScaleValue));
                  uiScaleInitialized = true;
               }
            }
            // The menu the person left open comes back with the overlay. The
            // styles change only; focus stays where Windows put it.
            const bool restoreEditing = editingWanted && !editing && !check;
            if (restoreEditing && set_overlay_editing(window, true)) {
               editing = true;
               std::fprintf(log, "INPUT t=%llums editing restored with the overlay\n",
                  static_cast<unsigned long long>(now - started));
               std::fflush(log);
            }
            showGame = !check;
         }
      }
      counters.target_process = targetPid;
      if (pacingChanged) {
         std::fprintf(log, "PACING mode=%u rate=%u effective=%u\n", pacingMode, pacingRate,
            pacer_rate(pacingRate));
         std::fflush(log);
         pacingChanged = false;
      }
      // A window about to be shown is filled first, so it never appears with
      // the contents of an earlier size.
      const double passTime = steady_seconds();
      const bool revealing = showGame && !IsWindowVisible(window);
      const bool menuActive = editing || menuOpen;
      static double menuDrawAt = 0.0;
      // An open menu stays responsive without forcing every pass to run the
      // whole PrismShade chain: arrivals still draw every client frame, and with
      // no new game frame the menu refreshes at most at 30 Hz.
      const bool menuIdleDue = menuActive && passTime - menuDrawAt >= (1.0 / 30.0);
      const bool drawRegardless = preview || check || revealing || menuIdleDue;
      const bool renderWanted = preview || check || showGame;
      bool drawsThisPass = false;
      if (renderWanted && currentColor && drawRegardless) {
         pacer.record_draw(passTime);
         drawsThisPass = true;
      } else if (renderWanted && currentColor && (freshFrame || gameFramePending || recorder.active())) {
         // Only real game frames feed the pacer. Calling should_draw on idle
         // passes spent its limited-pacing allowance on frames we were about to
         // veto anyway, so fresh arrivals then got starved to half rate.
         drawsThisPass = pacer.should_draw(passTime, freshFrame, gameFramePending);
      }
      // A hidden overlay has no surface the display reads; rendering it would
      // run the whole PrismShade chain for frames nobody sees. Idle redraws now
      // happen only through drawRegardless (menu, reveal, preview, check), so
      // stale frames never re-run PrismShade on either colour path. A record_draw
      // for a pass that did not draw would also shift the pacer's clock.
      if (freshFrame && !drawsThisPass) ++clientFramesVetoed;
      if (drawsThisPass && menuActive) menuDrawAt = passTime;
      if (drawsThisPass) {
         gameFramePending = false;
         if (!clientColour) {
            int scene[4]{};
            if (feed.scene_rect(scene)) {
               renderer->set_scene_depth_rect(scene[0], scene[1], scene[2], scene[3]);
            } else {
               renderer->set_scene_depth_rect(0, 0, 0, 0);
            }
         }
         // The capture path presents at once; the hook path keeps presenting
         // on the refresh, which also paces its loop.
         // Cost of the draw, and the four numbers a resize can disagree about:
         // client rect, swapchain, DPI, monitor. F11 changes the first two.
         LARGE_INTEGER drawStart{};
         QueryPerformanceCounter(&drawStart);
         renderer->set_menu_open(menuActive);
         // Automatically pause Frame Generation while recording a capture so
         // GPU/present bandwidth goes to clean, full-speed capture.
         renderer->set_framegen_live_config(liveFrameGenEnabled && !recorder.active(),
            liveFrameGenNumToGenerate, liveFrameGenAllowUnderUi, liveUpscaleMode,
            liveFrameGenAutoBypass, livePerformanceMode);
         renderer->set_neural_settings(liveNeuralSettings);
         const bool drew = renderer->draw(currentDepth, !windowCapture && !clientColourFresh, driverDepthExposed);
         {
            static bool ringLogged = false;
            if (renderer->color_ring_live() != ringLogged) {
               ringLogged = renderer->color_ring_live();
               const char *ringColourFormat = MS_STR(0x0301, "RING colour=%s\n");
            std::fprintf(log, ringColourFormat, ringLogged ? "host" : "capture");
               std::fflush(log);
            }
            static std::uint64_t ringRequestsLogged = 0;
            static std::uint64_t ringLayoutsLogged = 0;
            if (renderer->ring_requests() != ringRequestsLogged) {
               ringRequestsLogged = renderer->ring_requests();
               const char *ringRequestFormat = MS_STR(0x0302, "RING request=%llu shape=%ux%u error=0x%08lx\n");
            std::fprintf(log, ringRequestFormat,
                  static_cast<unsigned long long>(ringRequestsLogged),
                  renderer->ring_width(), renderer->ring_height(),
                  static_cast<unsigned long>(renderer->ring_error()));
               std::fflush(log);
            }
            if (renderer->ring_layouts() != ringLayoutsLogged) {
               ringLayoutsLogged = renderer->ring_layouts();
               const char *ringLayoutFormat = MS_STR(0x0303, "RING layout=%llu shape=%ux%u\n");
               std::fprintf(log, ringLayoutFormat,
                  static_cast<unsigned long long>(ringLayoutsLogged),
                  renderer->ring_width(), renderer->ring_height());
               std::fflush(log);
            }
         }
         LARGE_INTEGER drawEnd{};
         QueryPerformanceCounter(&drawEnd);
         {
            static LARGE_INTEGER qpc{};
            if (qpc.QuadPart == 0) QueryPerformanceFrequency(&qpc);
            const double ms = 1000.0 * static_cast<double>(drawEnd.QuadPart - drawStart.QuadPart)
               / static_cast<double>(qpc.QuadPart == 0 ? 1 : qpc.QuadPart);
            drawMsSum += ms;
            ++drawCount;
         }

         if (!drew) {
            if (FAILED(renderer->last_result())) {
               std::fprintf(log, "ERROR draw/presentation HRESULT=0x%08lx\n", static_cast<unsigned long>(renderer->last_result()));
               control.report(ControlStage::Failed, static_cast<DWORD>(renderer->last_result()));
               fatal = true;
               break;
            }
            // The frame was not presented; keep it pending so the next pass
            // retries the draw instead of silently consuming the client frame.
            if (freshFrame) gameFramePending = true;
            renderer->draw_menu();
            renderer->present();
            continue;
         }
         std::uint64_t presentedFrames = renderer->presented();
         if (renderer->interop_active()) {
            const FrameGenTelemetry fgt = renderer->frame_gen_telemetry();
            if (fgt.presentedFrames > presentedFrames) {
               presentedFrames = fgt.presentedFrames;
            }
            if (fgt.backendName != nullptr && std::strcmp(fgt.backendName, "dlss-g") == 0) {
               counters.framegen_backend = 1;
            } else if (fgt.backendName != nullptr && std::strcmp(fgt.backendName, "fsr-3.1") == 0) {
               counters.framegen_backend = 2;
            } else {
               counters.framegen_backend = 0;
            }
            counters.framegen_max_gen = fgt.maxFramesToGenerate;
            counters.framegen_multiplier = fgt.multiplier;
            counters.framegen_generating = fgt.generatingThisFrame ? 1u : 0u;
            counters.framegen_dlaa_supported = fgt.dlaaSupported ? 1u : 0u;
            counters.framegen_dlaa_active = fgt.dlaaActiveThisFrame ? 1u : 0u;
            counters.raytracing_supported = renderer->raytracing_available() ? 1u : 0u;
            counters.raytracing_active = (renderer->raytracing_available() && renderer->under_ui_active()
               && lastHardwareRayTracingRan) ? 1u : 0u;
            counters.raytracing_keyframes = renderer->raytracing_keyframes();
            counters.neural_available = renderer->neural_available() ? 1u : 0u;
            const bool overUiNeuralLive = !renderer->under_ui_active() && !livePerformanceMode
               && liveNeuralSettings.enabled != 0u && renderer->neural_available();
            counters.neural_active = (lastNeuralRan || overUiNeuralLive) ? 1u : 0u;
            counters.neural_dlss5_available = renderer->neural_dlss5_available() ? 1u : 0u;
            counters.neural_dlss5_active = renderer->neural_dlss5_active() ? 1u : 0u;
            counters.neural_work_width = renderer->neural_working_width();
            counters.neural_work_height = renderer->neural_working_height();
            _snprintf_s(counters.neural_status, sizeof(counters.neural_status), _TRUNCATE, "%s",
               renderer->neural_status());
         } else {
            counters.framegen_backend = 0;
            counters.framegen_max_gen = 0;
            counters.framegen_multiplier = 1;
            counters.framegen_generating = 0;
            counters.framegen_dlaa_supported = 0;
            counters.framegen_dlaa_active = 0;
            counters.raytracing_supported = 0;
            counters.raytracing_active = 0;
            counters.raytracing_keyframes = 0;
            lastHardwareRayTracingRan = false;
            counters.neural_available = 0;
            counters.neural_active = 0;
            counters.neural_dlss5_available = 0;
            counters.neural_dlss5_active = 0;
            counters.neural_work_width = 0;
            counters.neural_work_height = 0;
            counters.neural_status[0] = '\0';
            lastNeuralRan = false;
         }
         counters.framegen_requested = frameGenRequested ? 1u : 0u;
         counters.presented_frames = presentedFrames;
         // Recording reads the frame back to the CPU, so it runs at 30 a second:
         // the video is 30 fps and the sidecar carries the same frames, which keeps
         // the pairing exact and the cost predictable.
         const ULONGLONG recordIntervalMs = recordFps >= 90 ? 8ULL : recordFps >= 45 ? 16ULL : 33ULL;
         const ULONGLONG nowRecordTick = GetTickCount64();
         // When Under-UI is active, recording captures the raw pre-UI composite +
         // exact 0-lag scene depth directly in the Under-UI service block above.
         if (recorder.active() && !renderer->under_ui_active()
             && (lastRecordedAt == 0 || nowRecordTick - lastRecordedAt >= recordIntervalMs)) {
            // Advance the pacer before read_frame/submit so work time does not
            // drag 30 fps down to ~19 fps and trigger encoder frame padding.
            lastRecordedAt = (lastRecordedAt == 0 || nowRecordTick - lastRecordedAt > recordIntervalMs * 2)
               ? nowRecordTick : (lastRecordedAt + recordIntervalMs);
            // Always record the frame-exact colour + depth pair from read_frame()
            // directly instead of self-capturing the overlay window via WGC (which
            // lags 2-5 frames behind outputDepth_ and desyncs offline post-FX).
            std::vector<std::uint8_t> colourBytes;
            std::vector<float> depthPixels;
            UINT frameWidthOut = 0;
            UINT frameHeightOut = 0;
            if (renderer->read_frame(colourBytes, depthPixels, frameWidthOut, frameHeightOut)) {
               const UINT depthWidth = frameWidthOut;
               const UINT depthHeight = frameHeightOut;
               recorder.submit(colourBytes.data(), frameWidthOut, frameHeightOut, depthPixels.data(),
                  depthWidth, depthHeight);
            }
         } else if (!recorder.active() && (recordWindow || recordSelfTried)) {
            if (recordWindow) {
               recordWindow->stop();
               recordWindow.reset();
            }
            recordSelfTried = false;
         }
      } else if (!renderWanted) {
         // The overlay is hidden (game minimised or target gone): idle instead of
         // waking every composition to run the draw path for nothing.
         Sleep(10);
      }
      if (showGame) {
         const bool windowVisible = IsWindowVisible(window) != FALSE;
         const bool showAlignmentNeeded = !haveAlignedBounds || !lastAlignedShown || !windowVisible
            || !EqualRect(&lastAlignedBounds, &targetBounds) || overlayAlignmentDirty;
         if (showAlignmentNeeded) {
            if (!align_overlay_window(window, targetBounds, true)) {
               std::fprintf(log, "ERROR window show error=%lu\n", GetLastError()); control.report(ControlStage::Failed, GetLastError()); fatal = true; break;
            }
            lastAlignedBounds = targetBounds;
            haveAlignedBounds = true;
            lastAlignedShown = true;
            overlayAlignmentDirty = false;
         }
      }
      {
         static ULONGLONG frameLoggedAt = 0;
         static std::uint64_t previousPresented = 0;
         static std::uint64_t previousCaptured = 0;

         // Steady-state frames matter most during a menu-close regression.  Do
         // not gate this report on geometry changing, or the slowdown leaves no
         // trace at all.  Separate capture and present rates say which side lost.
         if (now - frameLoggedAt >= 1000) {
            RECT client{};
            GetClientRect(window, &client);
            UINT swapWidth = 0;
            UINT swapHeight = 0;
            renderer->present_size(swapWidth, swapHeight);
            const UINT dpi = GetDpiForWindow(window);
            const double seconds = frameLoggedAt == 0
               ? 0.0 : static_cast<double>(now - frameLoggedAt) / 1000.0;
            const auto presented = counters.presented_frames;
            const auto captured = counters.captured_frames;
            const double presentFps = seconds > 0.0
               ? static_cast<double>(presented - previousPresented) / seconds : 0.0;
            const double captureFps = seconds > 0.0
               ? static_cast<double>(captured - previousCaptured) / seconds : 0.0;
            frameLoggedAt = now;
            previousPresented = presented;
            previousCaptured = captured;
            MONITORINFO monitor{};
            monitor.cbSize = sizeof(monitor);
            GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor);
            const double drawAverage = drawCount != 0 ? drawMsSum / drawCount : 0.0;
            drawMsSum = 0.0;
            drawCount = 0;
            std::fprintf(log, "LOOP pass=%.2fms colour=%u fresh=%u current=%u\n",
               (steady_seconds() - passStarted) * 1000.0, clientColour ? 1U : 0U,
               clientColourFresh ? 1U : 0U, currentColor ? 1U : 0U);
            std::fprintf(log, "PRESENT ms=%.2f\n",
               renderer ? renderer->present_call_ms() : 0.0);
            std::fprintf(log, "IMPORT calls=%llu ok=%llu busy=%llu\n",
               static_cast<unsigned long long>(renderer->import_calls()),
               static_cast<unsigned long long>(renderer->import_ok()),
               static_cast<unsigned long long>(renderer->import_busy()));
            std::fprintf(log,
               "FRAME t=%llums client=%ldx%ld swap=%ux%u dpi=%u monitor=%ldx%ld draw=%.2fms "
               "present=%.1ffps capture=%.1ffps menu=%u driver-depth=%u ring=%u frame-gen=%u "
               "depth-bands=%u depth-copy=%u ring-entries=%llu frame-gen-now=%u paired=%u depth-sampled=%u "
               "client-frames=%llu client-last=%llu client-missing=%llu draw-veto=%llu dedup=%llu renderer-skipped=%llu\n",
               static_cast<unsigned long long>(now - started),
               client.right - client.left, client.bottom - client.top, swapWidth, swapHeight, dpi,
               monitor.rcMonitor.right - monitor.rcMonitor.left, monitor.rcMonitor.bottom - monitor.rcMonitor.top,
               drawAverage, presentFps, captureFps,
               (menuSeenAt != 0 && now - menuSeenAt < 1500) ? 1U : 0U, driverDepthExposed ? 1U : 0U,
               renderer->color_ring_live() ? 1U : 0U, renderer->frame_generation() ? 1U : 0U,
               renderer->last_depth_bands(), renderer->last_depth_copied() ? 1U : 0U,
               static_cast<unsigned long long>(renderer->ring_client_entries()),
               renderer->frame_generation_active() ? 1U : 0U,
               renderer->paired_depth_ready() ? 1U : 0U,
               renderer->depth_sampled_last_draw() ? 1U : 0U,
               static_cast<unsigned long long>(clientFramesImported),
               static_cast<unsigned long long>(clientLastFrame),
               static_cast<unsigned long long>(clientFramesMissing),
               static_cast<unsigned long long>(clientFramesVetoed),
               static_cast<unsigned long long>(clientImportsSkipped),
               static_cast<unsigned long long>(renderer->skipped_frames()));
            if (renderer->interop_active()) {
               const MotionVectorDiagnostics &mvd = renderer->motion_vector_diagnostics();
               std::fprintf(log,
                  "MV enabled=%u debug=%u underui=%u frames=%llu resets=%llu first=%llu resize=%llu "
                  "no_depth=%llu no_camera=%llu gap=%llu teleport=%llu angle=%llu fov=%llu "
                  "valid=%llu cam_missing=%llu depth_missing=%llu last_seq=%llu dt=%llums "
                  "dist=%.3f angle=%.3f fov=%.3f id_err=%.6g id_center=%.6g id_top=%.6g id_sky=%.6g\n",
                  (frameGenRequested || mvDebug) ? 1U : 0U, mvDebug ? 1U : 0U,
                  renderer->under_ui_active() ? 1U : 0U,
                  static_cast<unsigned long long>(mvd.frames),
                  static_cast<unsigned long long>(mvd.resets),
                  static_cast<unsigned long long>(mvd.reset_first),
                  static_cast<unsigned long long>(mvd.reset_resize),
                  static_cast<unsigned long long>(mvd.reset_no_depth),
                  static_cast<unsigned long long>(mvd.reset_no_camera),
                  static_cast<unsigned long long>(mvd.reset_gap),
                  static_cast<unsigned long long>(mvd.reset_teleport),
                  static_cast<unsigned long long>(mvd.reset_angle),
                  static_cast<unsigned long long>(mvd.reset_fov),
                  static_cast<unsigned long long>(mvd.camera_valid_frames),
                  static_cast<unsigned long long>(mvd.camera_missing_frames),
                  static_cast<unsigned long long>(mvd.depth_missing_frames),
                  static_cast<unsigned long long>(mvd.last_reset_sequence),
                  static_cast<unsigned long long>(mvd.last_gap_ms),
                  mvd.last_translation, mvd.last_rotation_deg, mvd.last_fov_step_deg,
                  mvd.identity_max_error, mvd.identity_center, mvd.identity_top, mvd.identity_sky);
                std::fprintf(log, "DEPTHSTATUS value=%u validated=%u shared=%u\n",
                   static_cast<unsigned>(sceneDepthStatus), renderer->depth_validated() ? 1U : 0U,
                   renderer->shared_depth_live() ? 1U : 0U);
                const FrameGenTelemetry fgt = renderer->frame_gen_telemetry();
                std::fprintf(log,
                   "FG backend=%s mode=%s active=%u gen_now=%u mult=%ux max_gen=%u dlaa=%u/%u real=%llu presented=%llu generated=%llu status=0x%x\n",
                   fgt.backendName, framegen_mode_name(frameGenMode),
                   fgt.active ? 1U : 0U, fgt.generatingThisFrame ? 1U : 0U,
                   fgt.multiplier, fgt.maxFramesToGenerate,
                   fgt.dlaaActiveThisFrame ? 1U : 0U, fgt.dlaaSupported ? 1U : 0U,
                   static_cast<unsigned long long>(fgt.realFrames),
                   static_cast<unsigned long long>(fgt.presentedFrames),
                   static_cast<unsigned long long>(fgt.generatedFrames),
                   fgt.lastStatus);
            }
            std::fflush(log);
         }
      }
      sync_input_hotkey(window, log);
      if (!preview && !check) poll_input_shortcut(window);
      const bool rendering = showGame && currentColor
         && (windowCapture || clientColourFresh || currentDepth)
         && renderer->last_result() == S_OK && IsWindowVisible(window);
      control.report(rendering ? ControlStage::Rendering : !currentColor ? ControlStage::WaitingColor
         : !currentDepth ? ControlStage::WaitingDepth : ControlStage::Inactive);
      if (check && currentDepth && depthControl && !depthRenderControl) depthRenderControl = renderer->check_depth();
      if (positiveDepth && colorControl && depthControl && depthRenderControl) {
         if (!SetEvent(positiveDepth.get())) {
            std::fprintf(log, "ERROR signal positive depth error=%lu\n", GetLastError());
            fatal = true;
            break;
         }
         positiveDepth.reset();
      }
      if (!currentColor) {
         Sleep(10);
      } else if (clientColourFresh || clientColour) {
         // Wait for the next client frame, a window message, or the next pacing
         // due time instead of spinning a Sleep(0) pass loop between arrivals.
         // The old yield ran ~250 full passes a second, each doing the Win32
         // foreground/bounds checks, for 120 frames of work.
         const double passEnd = steady_seconds();
         double untilDue = pacer.next_draw(passEnd, gameFramePending) - passEnd;
         if (untilDue < 0.0) untilDue = 0.0;
         // When the pacer just capped a high-FPS arrival (gameFramePending is
         // already set and untilDue > 0), sleep cleanly until paceTimer fires
         // instead of waking on every intermediate client frame just to veto it;
         // when paceTimer fires, take_latest_bridge_color grabs the newest frame
         // in one shot.
         const bool pacedWait = !drawsThisPass && gameFramePending && !colourAwaitingImport && untilDue > 0.0005;
         bool colourPending = !pacedWait && (feed.bridge_color_pending() || colourAwaitingImport);
         if (!pacedWait && !colourPending) {
            ResetEvent(feed.bridge_color_event());
            colourPending = feed.bridge_color_pending();
         }
         if (colourPending) untilDue = 0.0;
         if (!drawsThisPass && !colourPending && untilDue < 0.001) untilDue = 0.016;
         if (untilDue > 0.016) untilDue = 0.016;
         // The client waits only a few milliseconds for done under under-UI:
         // wake often enough to service a request the bridge poll has not
         // published yet.
         if (feed.under_ui() && untilDue > 0.004) untilDue = 0.004;
         wait_for_next_pass(pacedWait ? nullptr : feed.bridge_color_event(), feed.scene_request_event(), paceTimer.get(), untilDue);
      } else if (windowCapture) {
         const double passEnd = steady_seconds();
         double untilDue = pacer.next_draw(passEnd, gameFramePending) - passEnd;
         if (untilDue < 0.0) untilDue = 0.0;
         if (!drawsThisPass && untilDue < 0.001) untilDue = 0.016;
         if (untilDue > 0.016) untilDue = 0.016;
         if (feed.under_ui() && untilDue > 0.004) untilDue = 0.004;
         wait_for_next_pass(capture.frame_event(), feed.scene_request_event(), paceTimer.get(), untilDue);
      }
   }
   // Finalize any active capture cleanly before CRT static destructors run
   // (avoiding MFShutdown / worker-thread join deadlocks during process exit).
   if (recorder.active()) {
      recorder.stop();
   }
   UnregisterHotKey(window, OverlayInputHotkey);
   capture.stop();
   release_scene_textures();
   sceneLastServicedFrame = 0;
   feed.set_scene_ready(false);
   feed.stop();
   shutdown_engine();
   renderer.reset();
   std::fprintf(log, "STOP control=%s fatal=%u\n", passed ? "passed" : "not-passed-or-interactive", fatal ? 1U : 0U);
   if (IsWindow(window)) DestroyWindow(window);
   if (veh) RemoveVectoredExceptionHandler(veh);
   g_crashLog = nullptr;
   timeEndPeriod(1);
   return check || captureCheck ? (passed ? 0 : 1) : fatal ? 1 : 0;
   } catch (const std::exception &error) { std::fprintf(log, "ERROR overlay exception: %s\n", error.what()); }
   catch (...) { std::fputs("ERROR overlay unknown exception\n", log); }
   if (veh) RemoveVectoredExceptionHandler(veh);
   g_crashLog = nullptr;
   MessageBoxW(nullptr, L"Overlay startup or rendering failed. Send the devs the current overlay log.", L"PrismShade", MB_OK | MB_ICONERROR);
   return 1;
}
