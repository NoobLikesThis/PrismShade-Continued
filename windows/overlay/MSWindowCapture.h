#pragma once

#include "../platform/MSWin32.h"

#include <d3d11.h>
#include <wrl/client.h>
#include <memory>

namespace prismshade::windows {

// One Windows.Graphics.Capture session over one window. The frames arrive
// on the overlay's own D3D11 device and are polled from the render loop;
// nothing is loaded into the captured process (ADR 0038). The frames carry
// the window's composed surface, so a window covering it, such as the
// overlay, is not in them.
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

   // The newest frame since the last call, if there is one. `texture` is the
   // pool's surface and stays valid until the next call or stop; `width` and
   // `height` are the content inside it, from its top-left corner.
   bool next_frame(Microsoft::WRL::ComPtr<ID3D11Texture2D> &texture, UINT &width, UINT &height);

   HRESULT last_result() const;
   // Whether the session accepted the requests to leave the cursor out of the
   // frames and to draw no capture border; older Windows refuse the second.
   bool cursor_excluded() const;
   bool border_removed() const;
   // Frames the pool has handed over since start.
   unsigned long long frames() const;

private:
   struct State;
   std::unique_ptr<State> state_;
};

}
