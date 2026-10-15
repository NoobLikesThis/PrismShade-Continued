#pragma once

#include "../platform/MSWin32.h"

#include <d3d11.h>
#include <wrl/client.h>
#include <memory>

namespace prismshade::windows {

// One Windows.Graphics.Capture session over one window. The frames arrive
// on the overlay's own D3D11 device; the pool signals `frame_event` when one
// is waiting and the render loop takes the newest. Nothing is loaded into
// the captured process (ADR 0038). The frames carry the window's composed
// surface, so a window covering it, such as the overlay, is not in them.
class WindowCapture {
public:
   WindowCapture();
   ~WindowCapture();
   WindowCapture(const WindowCapture &) = delete;
   WindowCapture &operator=(const WindowCapture &) = delete;

   // Whether this Windows offers window capture at all; `result` carries
   // the HRESULT that says why not.
   static bool supported(HRESULT &result);

   bool start(HWND window, ID3D11Device *device);
   void stop();
   bool active() const;
   HWND window() const;

   // The newest frame since the last call, if there is one; older frames
   // waiting in the pool are dropped. `texture` is the pool's surface and
   // stays valid until the next call or stop; `width` and `height` are the
   // content inside it, from its top-left corner.
   bool next_frame(Microsoft::WRL::ComPtr<ID3D11Texture2D> &texture, UINT &width, UINT &height);

   HRESULT last_result() const;
   // Whether the session accepted the requests to leave the cursor out of the
   // frames and to draw no capture border; older Windows refuse the second.
   bool cursor_excluded() const;
   bool border_removed() const;
   // Whether the session accepted the shorter time between frames that lifts
   // Windows 11 24H2's 60 frames a second; older Windows have no such limit.
   bool interval_lowered() const;
   // Whether the pool signals `frame_event` as frames arrive.
   bool frame_event_registered() const;
   // An auto-reset event, set when a frame is waiting in the pool.
   HANDLE frame_event() const;
   // Frames the pool has handed over, dropped ones included.
   unsigned long long frames() const;

private:
   struct State;
   std::unique_ptr<State> state_;
};

}
