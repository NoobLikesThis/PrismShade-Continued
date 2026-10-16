#pragma once

#include "MSCaptureSource.h"

#include <memory>

namespace prismshade::windows {

struct DesktopCaptureState;

// Desktop Duplication of the monitor that shows the game, cut down to the
// game's client area (ADR 0040). Windows draws no capture border for it, which
// is why it exists: Windows 10 cannot drop the border of window capture.
//
// The monitor's frame holds whatever is on screen, the overlay included, so
// the overlay window is excluded from capture for as long as this source runs.
// A frame holds the game only while the game is visible on one monitor.
class DesktopCapture final : public CaptureSource {
public:
   explicit DesktopCapture(HWND excludedWindow);
   ~DesktopCapture() override;
   DesktopCapture(const DesktopCapture &) = delete;
   DesktopCapture &operator=(const DesktopCapture &) = delete;

   bool start(HWND window, ID3D11Device *device) override;
   void stop() override;
   bool active() const override;
   HWND window() const override;
   bool next_frame(Microsoft::WRL::ComPtr<ID3D11Texture2D> &texture, UINT &width, UINT &height) override;
   bool frame_is_client_area() const override;
   HRESULT last_result() const override;
   const char *name() const override;
   bool cursor_excluded() const override;
   bool border_removed() const override;
   bool interval_lowered() const override;
   bool frame_event_registered() const override;
   HANDLE frame_event() const override;
   unsigned long long frames() const override;

private:
   std::unique_ptr<DesktopCaptureState> state_;
};

}
