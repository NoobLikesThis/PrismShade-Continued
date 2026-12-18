#pragma once

#include "MSCapturePolicy.h"
#include "MSDesktopCapture.h"
#include "MSWindowCapture.h"

namespace prismshade::windows {

// The capture source the overlay runs on. It owns both mechanisms and starts
// the first that the policy and this Windows allow (ADR 0040): window capture
// without a border where Windows grants that, else the desktop path, else
// window capture with its border. Every other call goes to the one running.
class OverlayCapture final : public CaptureSource {
public:
   OverlayCapture(HWND overlayWindow, CaptureMode mode);
   ~OverlayCapture() override;
   OverlayCapture(const OverlayCapture &) = delete;
   OverlayCapture &operator=(const OverlayCapture &) = delete;

   bool start(HWND window, ID3D11Device *device) override;
   void stop() override;
   bool active() const override;
   bool needs_overlay_exclusion() const;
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
   CaptureMode mode_;
   // Windows does not change its answer about the border, so one refusal ends
   // the attempts at window capture without one.
   bool borderRefused_ = false;
   HRESULT lastResult_ = S_OK;
   WindowCapture window_;
   DesktopCapture desktop_;
   CaptureSource *current_ = nullptr;
};

}
