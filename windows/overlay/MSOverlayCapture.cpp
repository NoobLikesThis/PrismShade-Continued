#include "MSOverlayCapture.h"

namespace prismshade::windows {

OverlayCapture::OverlayCapture(HWND overlayWindow, CaptureMode mode) : mode_(mode), desktop_(overlayWindow)
{
}

OverlayCapture::~OverlayCapture()
{
   stop();
}

bool OverlayCapture::start(HWND window, ID3D11Device *device)
{
   stop();

   CaptureAttempt attempts[kMaximumCaptureAttempts]{};
   const std::size_t count = capture_attempts(mode_, borderRefused_, attempts);

   for (std::size_t index = 0; index < count; ++index) {
      const CaptureAttempt &attempt = attempts[index];
      CaptureSource &source = attempt.backend == CaptureBackend::Window ? static_cast<CaptureSource &>(window_)
                                                                        : static_cast<CaptureSource &>(desktop_);
      window_.set_borderless_required(attempt.borderlessRequired);

      if (source.start(window, device)) {
         current_ = &source;
         lastResult_ = S_OK;
         return true;
      }

      lastResult_ = source.last_result();
      const bool borderlessWindow = attempt.backend == CaptureBackend::Window && attempt.borderlessRequired;
      if (borderlessWindow && lastResult_ == kCaptureRefused) borderRefused_ = true;
   }

   return false;
}

void OverlayCapture::stop()
{
   window_.stop();
   desktop_.stop();
   current_ = nullptr;
}

bool OverlayCapture::active() const
{
   return current_ && current_->active();
}

bool OverlayCapture::needs_overlay_exclusion() const
{
   return current_ == &desktop_ && desktop_.active();
}

HWND OverlayCapture::window() const
{
   return current_ ? current_->window() : nullptr;
}

bool OverlayCapture::next_frame(Microsoft::WRL::ComPtr<ID3D11Texture2D> &texture, UINT &width, UINT &height)
{
   return current_ && current_->next_frame(texture, width, height);
}

bool OverlayCapture::frame_is_client_area() const
{
   return current_ && current_->frame_is_client_area();
}

HRESULT OverlayCapture::last_result() const
{
   const bool running = current_ != nullptr;
   return running ? current_->last_result() : lastResult_;
}

const char *OverlayCapture::name() const
{
   return current_ ? current_->name() : "none";
}

bool OverlayCapture::cursor_excluded() const
{
   return current_ && current_->cursor_excluded();
}

bool OverlayCapture::border_removed() const
{
   return current_ && current_->border_removed();
}

bool OverlayCapture::interval_lowered() const
{
   return current_ && current_->interval_lowered();
}

bool OverlayCapture::frame_event_registered() const
{
   return current_ && current_->frame_event_registered();
}

HANDLE OverlayCapture::frame_event() const
{
   return current_ ? current_->frame_event() : nullptr;
}

unsigned long long OverlayCapture::frames() const
{
   return window_.frames() + desktop_.frames();
}

}
