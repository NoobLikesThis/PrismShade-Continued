#include "MSDesktopCapture.h"

#include "MSCapturePolicy.h"
#include "MSOverlayWindow.h"

#include <dxgi1_5.h>

#include <algorithm>

namespace prismshade::windows {

namespace {

template <class Type>
using Pointer = Microsoft::WRL::ComPtr<Type>;

// WDA_EXCLUDEFROMCAPTURE, from Windows 10 version 2004. Declared here because
// an older SDK lacks it.
constexpr DWORD kExcludeFromCapture = 0x00000011;
constexpr DWORD kNoDisplayAffinity = 0x00000000;

// The desktop has no frame event, so the loop is woken on this period. The
// poll period bounds how many desktop frames can coalesce: at 8 ms (~125 Hz)
// a 144 Hz or 240 Hz game lost frames before the loop ever called
// AcquireNextFrame. 2 ms (~500 Hz) wakes the loop at least twice per frame at
// 240 Hz; the short blocking acquire below catches frames that arrive just
// after a pass so latency stays under one frame period.
constexpr LONG kPollMilliseconds = 2;
constexpr DWORD kAcquireTimeoutMilliseconds = 1;

// A lost duplication, as when the secure desktop is shown, is opened again no
// more often than this.
constexpr ULONGLONG kRebuildMilliseconds = 250;

unsigned long windows_build()
{
   using VersionQuery = LONG(WINAPI *)(OSVERSIONINFOW *);
   const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
   const VersionQuery query = ntdll ? function_address<VersionQuery>(ntdll, "RtlGetVersion") : nullptr;
   OSVERSIONINFOW information{};
   information.dwOSVersionInfoSize = sizeof(information);
   const bool answered = query && query(&information) == 0;
   return answered ? information.dwBuildNumber : 0;
}

}

struct DesktopCaptureState {
   HWND excluded = nullptr;
   HWND window = nullptr;
   DWORD previousAffinity = 0;
   bool affinityApplied = false;
   HMONITOR monitor = nullptr;
   RECT monitorBounds{};
   bool inactive = false;
   ULONGLONG lastRebuild = 0;
   HRESULT lastResult = S_OK;
   unsigned long long frames = 0;
   Pointer<ID3D11Device> device;
   Pointer<ID3D11DeviceContext> context;
   Pointer<IDXGIOutputDuplication> duplication;
   Pointer<ID3D11Texture2D> client;
   Handle pollTimer;
};

namespace {

// Opens the duplication of the output that shows the game. The output must
// belong to the adapter of `state.device`; on a machine whose monitor is wired
// to the other adapter there is none, and the overlay falls back.
HRESULT open_duplication(DesktopCaptureState &state)
{
   state.duplication.Reset();
   state.monitor = MonitorFromWindow(state.window, MONITOR_DEFAULTTONEAREST);
   MONITORINFO information{};
   information.cbSize = sizeof(information);
   const bool measured = state.monitor && GetMonitorInfoW(state.monitor, &information);
   if (!measured) return HRESULT_FROM_WIN32(ERROR_INVALID_MONITOR_HANDLE);
   state.monitorBounds = information.rcMonitor;

   Pointer<IDXGIDevice> dxgiDevice;
   HRESULT result = state.device.As(&dxgiDevice);
   if (FAILED(result)) return result;
   Pointer<IDXGIAdapter> adapter;
   result = dxgiDevice->GetAdapter(adapter.GetAddressOf());
   if (FAILED(result)) return result;

   Pointer<IDXGIOutput> output;
   for (UINT index = 0;; ++index) {
      Pointer<IDXGIOutput> candidate;
      if (adapter->EnumOutputs(index, candidate.GetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
      DXGI_OUTPUT_DESC description{};
      const bool showsGame = SUCCEEDED(candidate->GetDesc(&description)) && description.Monitor == state.monitor;
      if (showsGame) {
         output = candidate;
         break;
      }
   }
   if (!output) return kCaptureRefused;

   // An eight-bit format keeps the frame the one the effects expect; with the
   // desktop in HDR, Windows converts it down.
   const DXGI_FORMAT formats[] = {DXGI_FORMAT_B8G8R8A8_UNORM};
   Pointer<IDXGIOutput5> output5;
   result = output.As(&output5);
   if (SUCCEEDED(result)) {
      result = output5->DuplicateOutput1(state.device.Get(), 0, 1, formats, state.duplication.GetAddressOf());
   }
   if (FAILED(result)) {
      Pointer<IDXGIOutput1> output1;
      result = output.As(&output1);
      if (FAILED(result)) return result;
      result = output1->DuplicateOutput(state.device.Get(), state.duplication.GetAddressOf());
      if (FAILED(result)) return result;
   }

   DXGI_OUTDUPL_DESC description{};
   state.duplication->GetDesc(&description);
   const bool upright = description.Rotation == DXGI_MODE_ROTATION_IDENTITY || description.Rotation == DXGI_MODE_ROTATION_UNSPECIFIED;
   if (!upright) {
      state.duplication.Reset();
      return kCaptureRefused;
   }
   return S_OK;
}

// Copies the game's client area out of the desktop frame into a texture of its
// own, so the duplication's frame can be released at once.
bool copy_client(DesktopCaptureState &state, IDXGIResource *resource, UINT &width, UINT &height)
{
   Pointer<ID3D11Texture2D> desktop;
   if (FAILED(resource->QueryInterface(IID_PPV_ARGS(desktop.GetAddressOf())))) return false;

   RECT clientBounds{};
   if (!target_client_bounds(state.window, clientBounds)) return false;

   const ScreenRect client{clientBounds.left, clientBounds.top, clientBounds.right, clientBounds.bottom};
   const ScreenRect monitor{state.monitorBounds.left, state.monitorBounds.top, state.monitorBounds.right, state.monitorBounds.bottom};
   CaptureCrop crop{};
   D3D11_TEXTURE2D_DESC source{};
   desktop->GetDesc(&source);
   const bool onMonitor = client_inside_monitor(client, monitor, crop);
   const bool inFrame = onMonitor && crop.left + crop.width <= source.Width && crop.top + crop.height <= source.Height;
   if (!inFrame) {
      state.lastResult = kCaptureRefused;
      return false;
   }

   D3D11_TEXTURE2D_DESC target{};
   if (state.client) state.client->GetDesc(&target);
   const bool fits = state.client && target.Width == crop.width && target.Height == crop.height && target.Format == source.Format;
   if (!fits) {
      target = {};
      target.Width = crop.width;
      target.Height = crop.height;
      target.MipLevels = target.ArraySize = target.SampleDesc.Count = 1;
      target.Format = source.Format;
      target.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      const HRESULT created = state.device->CreateTexture2D(&target, nullptr, state.client.ReleaseAndGetAddressOf());
      if (FAILED(created)) {
         state.lastResult = created;
         return false;
      }
   }

   const D3D11_BOX region{crop.left, crop.top, 0, crop.left + crop.width, crop.top + crop.height, 1};
   state.context->CopySubresourceRegion(state.client.Get(), 0, 0, 0, 0, desktop.Get(), 0, &region);
   width = crop.width;
   height = crop.height;
   return true;
}

}

DesktopCapture::DesktopCapture(HWND excludedWindow) : state_(std::make_unique<DesktopCaptureState>())
{
   state_->excluded = excludedWindow;
}

DesktopCapture::~DesktopCapture()
{
   stop();
}

bool DesktopCapture::start(HWND window, ID3D11Device *device)
{
   stop();
   DesktopCaptureState &state = *state_;
   auto fail = [this, &state](HRESULT result) {
      stop();
      state.lastResult = result;
      return false;
   };

   const bool usable = window && device && state.excluded && IsWindow(state.excluded);
   if (!usable) return fail(E_INVALIDARG);
   if (!desktop_capture_available(windows_build())) return fail(kCaptureRefused);
   state.window = window;
   state.device = device;
   device->GetImmediateContext(state.context.GetAddressOf());

   // The monitor's frame would otherwise hold the overlay drawn over the game,
   // and the overlay would shade its own output. Remember the previous affinity
   // so stop() restores the normal capturable state instead of forcing one.
   DWORD previousAffinity = kNoDisplayAffinity;
   if (!GetWindowDisplayAffinity(state.excluded, &previousAffinity)) previousAffinity = kNoDisplayAffinity;
   state.previousAffinity = previousAffinity;
   if (!SetWindowDisplayAffinity(state.excluded, kExcludeFromCapture)) return fail(HRESULT_FROM_WIN32(GetLastError()));
   state.affinityApplied = true;
   DWORD affinity = kNoDisplayAffinity;
   const bool excluded = GetWindowDisplayAffinity(state.excluded, &affinity) && affinity == kExcludeFromCapture;
   if (!excluded) return fail(kCaptureRefused);

   const HRESULT opened = open_duplication(state);
   if (FAILED(opened)) return fail(opened);

   state.pollTimer.reset(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));
   if (!state.pollTimer) state.pollTimer.reset(CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS));
   if (state.pollTimer) {
      LARGE_INTEGER due{};
      due.QuadPart = -10000LL * kPollMilliseconds;
      SetWaitableTimer(state.pollTimer.get(), &due, kPollMilliseconds, nullptr, nullptr, FALSE);
   }

   state.lastRebuild = 0;
   state.inactive = false;
   state.lastResult = S_OK;
   return true;
}

void DesktopCapture::stop()
{
   DesktopCaptureState &state = *state_;
   if (state.pollTimer) CancelWaitableTimer(state.pollTimer.get());
   state.pollTimer.reset();
   state.client.Reset();
   state.duplication.Reset();
   state.context.Reset();
   state.device.Reset();
   const bool restorable = state.affinityApplied && state.excluded && IsWindow(state.excluded);
   if (restorable) SetWindowDisplayAffinity(state.excluded, state.previousAffinity);
   state.affinityApplied = false;
   state.previousAffinity = kNoDisplayAffinity;
   state.window = nullptr;
   state.monitor = nullptr;
   state.monitorBounds = {};
   state.inactive = false;
}

bool DesktopCapture::active() const
{
   return state_->window != nullptr && !state_->inactive;
}

HWND DesktopCapture::window() const
{
   return state_->window;
}

bool DesktopCapture::next_frame(Pointer<ID3D11Texture2D> &texture, UINT &width, UINT &height)
{
   DesktopCaptureState &state = *state_;
   if (!state.window || state.inactive) return false;

   const bool monitorChanged = state.duplication && MonitorFromWindow(state.window, MONITOR_DEFAULTTONEAREST) != state.monitor;
   if (monitorChanged) {
      state.duplication.Reset();
      state.lastRebuild = 0;
   }

   if (!state.duplication) {
      const ULONGLONG now = GetTickCount64();
      const bool rebuildDue = state.lastRebuild == 0 || now - state.lastRebuild >= kRebuildMilliseconds;
      if (!rebuildDue) return false;
      state.lastRebuild = now;
      const HRESULT opened = open_duplication(state);
      if (FAILED(opened)) {
         state.lastResult = opened;
         const HRESULT removed = state.device ? state.device->GetDeviceRemovedReason() : S_OK;
         if (FAILED(removed)) {
            state.lastResult = removed;
            state.inactive = true;
         } else if (opened == kCaptureRefused) {
            // The game moved to a monitor on another adapter (or a rotated
            // one): stop being active so the host can take the window path.
            state.inactive = true;
         }
         return false;
      }
   }

   DXGI_OUTDUPL_FRAME_INFO information{};
   Pointer<IDXGIResource> resource;
   // Block briefly for the frame instead of only sampling on the poll tick:
   // a frame that arrives just after a pass is picked up at once rather than
   // waiting for the next wakeup and coalescing with the one after it.
   const HRESULT acquired = state.duplication->AcquireNextFrame(kAcquireTimeoutMilliseconds, &information, resource.GetAddressOf());
   if (acquired == DXGI_ERROR_WAIT_TIMEOUT) return false;
   if (FAILED(acquired)) {
      state.lastResult = acquired;
      const HRESULT removed = state.device ? state.device->GetDeviceRemovedReason() : S_OK;
      if (FAILED(removed)) {
         state.lastResult = removed;
         state.inactive = true;
      }
      state.duplication.Reset();
      state.lastRebuild = GetTickCount64();
      return false;
   }

   // A zero present time means only the pointer moved; the image is the one
   // already handed over.
   const bool imageUpdated = information.LastPresentTime.QuadPart != 0;
   const bool copied = imageUpdated && copy_client(state, resource.Get(), width, height);
   // DXGI requires the acquired resource released before the frame; holding it
   // across ReleaseFrame makes the next AcquireNextFrame return INVALID_CALL.
   resource.Reset();
   const HRESULT released = state.duplication->ReleaseFrame();
   if (FAILED(released)) {
      state.lastResult = released;
      state.duplication.Reset();
      state.lastRebuild = GetTickCount64();
      return false;
   }
   if (!copied) return false;

   texture = state.client;
   state.frames += std::max<UINT>(information.AccumulatedFrames, 1);
   state.lastResult = S_OK;
   return true;
}

bool DesktopCapture::frame_is_client_area() const
{
   return true;
}

HRESULT DesktopCapture::last_result() const
{
   return state_->lastResult;
}

const char *DesktopCapture::name() const
{
   return "desktop";
}

bool DesktopCapture::cursor_excluded() const
{
   return true;
}

bool DesktopCapture::border_removed() const
{
   return true;
}

bool DesktopCapture::interval_lowered() const
{
   return false;
}

bool DesktopCapture::frame_event_registered() const
{
   return false;
}

HANDLE DesktopCapture::frame_event() const
{
   return state_->pollTimer.get();
}

unsigned long long DesktopCapture::frames() const
{
   return state_->frames;
}

}
