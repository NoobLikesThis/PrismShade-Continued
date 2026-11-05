#pragma once

#include "../platform/MSWin32.h"

#include <d3d11.h>
#include <wrl/client.h>

namespace prismshade::windows {

// ERROR_NOT_SUPPORTED as an HRESULT: the capture source understood the request
// and refused it, for example a window border Windows will not drop.
constexpr HRESULT kCaptureRefused = static_cast<HRESULT>(0x80070032UL);

// One way of taking the game's frame from outside its process (ADR 0038,
// ADR 0040). The render loop asks for the newest frame and never learns which
// mechanism produced it.
class CaptureSource {
public:
   virtual ~CaptureSource() = default;

   virtual bool start(HWND window, ID3D11Device *device) = 0;
   virtual void stop() = 0;
   virtual bool active() const = 0;
   virtual HWND window() const = 0;

   // The newest frame since the last call, if there is one. `texture` stays
   // valid until the next call or stop; `width` and `height` are the content
   // inside it, from its top-left corner.
   virtual bool next_frame(Microsoft::WRL::ComPtr<ID3D11Texture2D> &texture, UINT &width, UINT &height) = 0;

   // Whether the frame holds only the game's client area, so the caller must
   // not cut the client area out of it again.
   virtual bool frame_is_client_area() const = 0;

   virtual HRESULT last_result() const = 0;
   virtual const char *name() const = 0;
   virtual bool cursor_excluded() const = 0;
   // Whether the game is shown without a capture border.
   virtual bool border_removed() const = 0;
   virtual bool interval_lowered() const = 0;
   virtual bool frame_event_registered() const = 0;
   // An auto-reset handle that is signaled when a pass could find a frame, or
   // null when the source has none.
   virtual HANDLE frame_event() const = 0;
   // Frames handed over, dropped ones included.
   virtual unsigned long long frames() const = 0;
};

}
