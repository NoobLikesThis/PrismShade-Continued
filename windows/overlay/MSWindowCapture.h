#pragma once

#include "MSCaptureSource.h"

#include <memory>

namespace prismshade::windows {

// One Windows.Graphics.Capture session over one window. The frames arrive
// on the overlay's own D3D11 device; the pool signals `frame_event` as frames
// arrive and the render loop takes them in order. A closed capture item marks
// the session inactive so the host restarts capture. Nothing is loaded into
// the captured process (ADR 0038). The frames carry the window's composed
// surface, so a window covering it, such as the overlay, is not in them.
class WindowCapture final : public CaptureSource {
public:
   WindowCapture();
   ~WindowCapture() override;
   WindowCapture(const WindowCapture &) = delete;
   WindowCapture &operator=(const WindowCapture &) = delete;

   // Whether this Windows offers window capture at all; `result` carries
   // the HRESULT that says why not.
   static bool supported(HRESULT &result);

   // When set, a start that cannot turn the capture border off fails with
   // `kCaptureRefused` before capture begins, so no border is ever drawn.
   void set_borderless_required(bool required);

   bool start(HWND window, ID3D11Device *device) override;
   void stop() override;
   bool active() const override;
   HWND window() const override;

   // The oldest frame since the last call, if there is one; frames are kept in
   // order in a small bounded queue and the oldest is dropped only when the
   // consumer falls behind. `texture` is the pool's surface and stays valid
   // until the next call or stop; `width` and `height` are the content inside
   // it, from its top-left corner.
   bool next_frame(Microsoft::WRL::ComPtr<ID3D11Texture2D> &texture, UINT &width, UINT &height) override;
   bool frame_is_client_area() const override;

   HRESULT last_result() const override;
   const char *name() const override;
   // Whether the session accepted the requests to leave the cursor out of the
   // frames and to draw no capture border; older Windows refuse the second.
   bool cursor_excluded() const override;
   bool border_removed() const override;
   // Whether the session accepted the shorter time between frames that lifts
   // Windows 11 24H2's 60 frames a second; older Windows have no such limit.
   bool interval_lowered() const override;
   // Whether the pool signals `frame_event` as frames arrive.
   bool frame_event_registered() const override;
   // An auto-reset event, set when a frame is waiting in the pool.
   HANDLE frame_event() const override;
   // Frames the pool has handed over, dropped ones included.
   unsigned long long frames() const override;

private:
   struct State;
   std::unique_ptr<State> state_;
};

}
