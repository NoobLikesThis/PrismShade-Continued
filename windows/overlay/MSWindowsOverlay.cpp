#include "MSOverlayRender.h"
#include "MSOverlayFeed.h"
#include "MSOverlayLaunch.h"
#include "MSOverlayWindow.h"
#include "../controller/MSControlPipe.h"
#include "../platform/MSProcessLog.h"
#include "MSWindowsHost.h"

#include <shellapi.h>
#include <dwmapi.h>
#include <cmath>
#include <filesystem>
#include <memory>
#include <atomic>
#include <exception>

using namespace prismshade::windows;

static bool editing = false;
static DWORD targetPid = 0;
static HWND targetWindow = nullptr;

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
                     std::fprintf(log, "CONTROL disconnected error=%lu\n", GetLastError());
                  }
                  if (GetTickCount64() - failedSince > 3000) { failure_ = GetLastError(); quit_ = true; break; }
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
         if (GetTickCount64() - unavailableSince > 3000) {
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

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM key, LPARAM data)
{
   if (message == WM_CLOSE) { DestroyWindow(window); return 0; }
   if (message == WM_DESTROY) { PostQuitMessage(0); return 0; }
   if (message == WM_HOTKEY && key == 1) {
      const HWND foreground = GetForegroundWindow();
      const bool active = foreground == targetWindow || (editing && foreground == window);
      if (!targetWindow || !IsWindowVisible(window) || !active) return 0;
      if (!set_overlay_editing(window, !editing)) return 0;
      editing = !editing;
      SetForegroundWindow(editing ? window : targetWindow);
      return 0;
   }
   if (message == WM_DWMCOMPOSITIONCHANGED && targetPid != 0) {
      if (!configure_overlay_window(window)) ShowWindow(window, SW_HIDE);
      return 0;
   }
   if (message == WM_ERASEBKGND && targetPid != 0) return 1;
   if (message == WM_NCHITTEST && targetPid != 0 && !editing) return HTTRANSPARENT;
   if (message == WM_MOUSEACTIVATE && targetPid != 0 && !editing) return MA_NOACTIVATE;
   return DefWindowProcW(window, message, key, data);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, wchar_t *, int)
{
   wchar_t executable[32768]{};
   GetModuleFileNameW(nullptr, executable, 32768);
   const auto directory = std::filesystem::path(executable).parent_path();
   SetCurrentDirectoryW(directory.c_str());
   ProcessLog processLog(directory, L"overlay");
   FILE *log = processLog.file();
   if (!log) {
      MessageBoxW(nullptr, L"Cannot create a log in the kit folder or LOCALAPPDATA\\PrismShade\\Logs.", L"PrismShade log failure", MB_OK | MB_ICONERROR);
      return 1;
   }
   try {
   int count = 0;
   wchar_t **arguments = CommandLineToArgvW(GetCommandLineW(), &count);
   if (!arguments) { std::fprintf(log, "ERROR command line parsing error=%lu\n", GetLastError()); return 1; }
   const OverlayLaunch launch = overlay_launch(count, arguments);
   LocalFree(arguments);
   if (launch.mode == OverlayMode::Invalid) { std::fputs("ERROR invalid launch arguments\n", log); return 2; }
   const bool check = launch.mode == OverlayMode::Check || launch.mode == OverlayMode::ManualCheck;
   const bool preview = launch.mode == OverlayMode::Setup;
   const bool manual = launch.mode == OverlayMode::Manual || launch.mode == OverlayMode::ManualCheck;
   targetPid = launch.pid;
   std::fprintf(log, "START mode=%s target=%lu\n", preview ? "setup" : check ? "check" : manual ? "manual" : "game", targetPid);
   SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
   WNDCLASSW windowClass{};
   windowClass.lpfnWndProc = window_proc;
   windowClass.hInstance = instance;
   windowClass.lpszClassName = RendererWindowClass;
   windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
   RegisterClassW(&windowClass);
   const DWORD extended = preview ? 0 : OverlayExtendedStyle;
   const DWORD style = preview ? WS_OVERLAPPEDWINDOW : OverlayWindowStyle;
   HWND window = CreateWindowExW(extended, windowClass.lpszClassName,
      preview ? L"PrismShade ReShade setup preview - Home opens ReShade" : L"PrismShade overlay",
      style, 100, 100, 960, 600, nullptr, nullptr, instance, nullptr);
   if (!window) { std::fprintf(log, "ERROR CreateWindowEx error=%lu\n", GetLastError()); return 1; }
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
   if (!preview) {
      if (!configure_overlay_window(window)) {
         if (log) std::fputs("ERROR transparent window configuration failed\n", log);
         DestroyWindow(window);
         return 1;
      }
      if (!check && !RegisterHotKey(window, 1, MOD_CONTROL | MOD_NOREPEAT, VK_HOME) && log)
         std::fputs("INPUT Ctrl+Home unavailable: shortcut already registered\n", log);
   }
   OverlayFeed feed(targetPid);
   if (!preview && !feed.start(log)) { std::fprintf(log, "ERROR feed startup error=%lu\n", GetLastError()); control.report(ControlStage::Failed, GetLastError()); DestroyWindow(window); return 1; }
   std::unique_ptr<OverlayRender> renderer;
   ColorFrame color{};
   DepthHeader depth{};
   std::vector<float> pixels;
   bool depthReady = false;
   bool colorControl = false;
   bool depthControl = false;
   bool depthRenderControl = false;
   bool passed = false;
   bool done = false;
   bool fatal = false;
   DWORD loggedColorError = MAXDWORD;
   DWORD loggedDepthError = MAXDWORD;
   HRESULT loggedImportResult = S_OK;
   std::uint64_t copiedTime = 0;
   std::uint64_t renderingAdapter = 0;
   const char *windowState = nullptr;
   RECT loggedBounds{};
   const ULONGLONG deadline = GetTickCount64() + 18000;
   while (!done) {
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
      if (!preview && (feed.color_error() != loggedColorError || feed.depth_error() != loggedDepthError)) {
         loggedColorError = feed.color_error(); loggedDepthError = feed.depth_error();
         std::fprintf(log, "PIPE color-error=%lu depth-error=%lu (0=connected)\n", loggedColorError, loggedDepthError);
      }
      if (feed.failure() != 0) { std::fprintf(log, "ERROR feed worker failure code=%lu\n", feed.failure()); control.report(ControlStage::Failed, feed.failure()); fatal = true; break; }
      if (check && GetTickCount64() > deadline) break;
      const bool hasColor = preview || feed.color(color);
      if (renderer && !preview && hasColor && renderingAdapter != color.frame.adapter) {
         ShowWindow(window, SW_HIDE);
         renderer.reset();
         copiedTime = 0;
         depthReady = false;
      }
      if (!renderer && hasColor) {
         renderer = std::make_unique<OverlayRender>();
         if (!renderer->initialize(window, preview ? 0 : color.frame.adapter) || (preview && !renderer->preview())) {
            std::fprintf(log, "ERROR D3D11 overlay initialization HRESULT=0x%08lx\n", static_cast<unsigned long>(renderer->last_result()));
            control.report(ControlStage::Failed, static_cast<DWORD>(renderer->last_result()));
            fatal = true;
            break;
         }
         renderingAdapter = preview ? 0 : color.frame.adapter;
         if (log) { std::fputs("START backend=d3d11 click-through=default\n", log); std::fflush(log); }
         if (preview) ShowWindow(window, SW_SHOW);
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
      const auto previousIndex = renderer->copied_index();
      if (!preview && hasColor) {
         const bool imported = renderer->import_color(color);
         if (!imported && renderer->last_result() != loggedImportResult) {
            loggedImportResult = renderer->last_result();
            std::fprintf(log, "COLOR import failed HRESULT=0x%08lx\n", static_cast<unsigned long>(loggedImportResult));
         }
         if (imported && renderer->copied_index() != previousIndex) {
            copiedTime = color.capturedMilliseconds;
            if (check && !colorControl) colorControl = renderer->check_color();
         }
      }
      if (!preview && feed.depth(depth, pixels)) {
         if (check && depth.reason == DepthReason::Candidate && depth.width == 640 && depth.height == 360) {
            depthControl = std::fabs(pixels[180U * 640U + 160U] - 0.2F) < 0.005F
               && std::fabs(pixels[180U * 640U + 480U] - 0.8F) < 0.005F;
         }
         depthReady = renderer->upload_depth(depth, pixels);
         if (log) {
            std::fprintf(log, "DEPTH status=%u frame=%llu size=%ux%u uploaded=%u\n",
               static_cast<unsigned int>(depth.reason), static_cast<unsigned long long>(depth.frame),
               depth.width, depth.height, depthReady ? 1U : 0U);
            std::fflush(log);
         }
         if (check && colorControl && depthControl && depthRenderControl
            && depth.reason == DepthReason::NoCandidate) { passed = true; break; }
      }
      const ULONGLONG now = GetTickCount64();
      const bool currentColor = preview || (hasColor && now >= copiedTime && now - copiedTime <= 1000);
      const bool currentDepth = preview || (depthReady && now >= depth.capturedMilliseconds
         && now - depth.capturedMilliseconds <= 250);
      RECT targetBounds{};
      bool showGame = false;
      if (preview) {
         RECT rect{};
         GetClientRect(window, &rect);
         if (rect.right > 0 && rect.bottom > 0) renderer->resize(static_cast<UINT>(rect.right), static_cast<UINT>(rect.bottom));
      } else {
         targetWindow = process_window(targetPid);
         DWORD foreground = 0;
         GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
         const bool active = foreground == targetPid || (editing && foreground == GetCurrentProcessId());
         const bool frameReady = currentColor && currentDepth;
         const bool targetReady = target_client_bounds(targetWindow, targetBounds);
         const char *state = !currentColor ? "color-unavailable-or-stale"
            : !currentDepth ? "depth-unavailable-or-stale"
            : !targetReady ? "target-unavailable-or-minimized"
            : !active && !check ? "game-inactive" : "ready";
         const bool stateChanged = !windowState || std::strcmp(state, windowState) != 0;
         const bool boundsChangedForLog = !EqualRect(&targetBounds, &loggedBounds);
         if (log && (stateChanged || boundsChangedForLog)) {
            std::fprintf(log, "WINDOW state=%s input=%s bounds=%ld,%ld,%ld,%ld\n", state,
               editing ? "editing" : "click-through", targetBounds.left, targetBounds.top,
               targetBounds.right, targetBounds.bottom);
            std::fflush(log);
         }
         windowState = state;
         loggedBounds = targetBounds;
         if (!frameReady || !targetReady || (!active && !check)) {
            ShowWindow(window, SW_HIDE);
            if (editing && set_overlay_editing(window, false)) editing = false;
         } else {
            const auto width = static_cast<UINT>(targetBounds.right - targetBounds.left);
            const auto height = static_cast<UINT>(targetBounds.bottom - targetBounds.top);
            RECT previous{};
            const bool previousBoundsValid = GetWindowRect(window, &previous) != FALSE;
            const bool sizeChanged = !previousBoundsValid || previous.right - previous.left != static_cast<LONG>(width)
               || previous.bottom - previous.top != static_cast<LONG>(height);
            if (sizeChanged) ShowWindow(window, SW_HIDE);
            if (!align_overlay_window(window, targetBounds, false)) {
               std::fprintf(log, "ERROR window alignment error=%lu\n", GetLastError()); control.report(ControlStage::Failed, GetLastError()); fatal = true; break;
            }
            if (!renderer->resize(width, height)) {
               std::fprintf(log, "ERROR swapchain resize HRESULT=0x%08lx\n", static_cast<unsigned long>(renderer->last_result()));
               control.report(ControlStage::Failed, static_cast<DWORD>(renderer->last_result())); fatal = true; break;
            }
            showGame = !check;
         }
      }
      if (currentColor && !renderer->draw(currentDepth)) {
         std::fprintf(log, "ERROR draw/presentation HRESULT=0x%08lx\n", static_cast<unsigned long>(renderer->last_result()));
         control.report(ControlStage::Failed, static_cast<DWORD>(renderer->last_result())); fatal = true; break;
      }
      if (showGame && !align_overlay_window(window, targetBounds, true)) {
         std::fprintf(log, "ERROR window show error=%lu\n", GetLastError()); control.report(ControlStage::Failed, GetLastError()); fatal = true; break;
      }
      const bool rendering = showGame && currentColor && currentDepth && renderer->last_result() == S_OK && IsWindowVisible(window);
      control.report(rendering ? ControlStage::Rendering : !currentColor ? ControlStage::WaitingColor
         : !currentDepth ? ControlStage::WaitingDepth : ControlStage::Inactive);
      if (check && currentDepth && depthControl && !depthRenderControl) depthRenderControl = renderer->check_depth();
      if (!currentColor) Sleep(10);
   }
   UnregisterHotKey(window, 1);
   feed.stop();
   std::fprintf(log, "STOP control=%s fatal=%u\n", passed ? "passed" : "not-passed-or-interactive", fatal ? 1U : 0U);
   if (IsWindow(window)) DestroyWindow(window);
   return check ? (passed ? 0 : 1) : fatal ? 1 : 0;
   } catch (const std::exception &error) { std::fprintf(log, "ERROR overlay exception: %s\n", error.what()); }
   catch (...) { std::fputs("ERROR overlay unknown exception\n", log); }
   MessageBoxW(nullptr, L"Overlay startup or rendering failed. Send the devs the current overlay log.", L"PrismShade", MB_OK | MB_ICONERROR);
   return 1;
}
