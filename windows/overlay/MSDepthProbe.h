#pragma once

// Validates the depth the overlay is about to hand ReShade, on the GPU.
//
// The depth image is resampled into a 64x36 R32 target by a pixel shader that
// loads straight from the uploaded depth texture, copied into a staging texture
// and checked on the CPU.  Sampling through the GPU means the check sees exactly
// the bytes the effects will read, through the same resource a shader sees,
// rather than trusting what the host said it sent.
//
// One probe runs at a time and nothing blocks: the readback is polled with
// D3D11_MAP_FLAG_DO_NOT_WAIT, so a frame that is still drawing just tries again
// on the next one.

// windows.h defines min/max as macros, which breaks std::min/std::max in every
// translation unit that includes this header first; nothing here wants them.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "MSDepthSamples.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <chrono>

namespace prismshade::windows {

class DepthProbe {
public:
   // True once a sampled grid passed validation.  Latching is deliberate: one
   // validated frame is enough to know the handoff is real, and re-validating
   // every frame would only re-prove it.
   bool validated() const { return verified_; }
   // Footprint of the scene inside the depth image, in the 64x36 sample grid:
   // a client that renders the scene at a lower internal resolution fills only
   // part of the target.  False until a measurement has landed.
   void measure(bool on) { measuring_ = on; }
   bool bounds(unsigned &left, unsigned &top, unsigned &right, unsigned &bottom) const
   {
      if (!boundsValid_) return false;
      left = boundLeft_;
      top = boundTop_;
      right = boundRight_;
      bottom = boundBottom_;
      return true;
   }
   HRESULT result() const { return last_; }
   // Drops the target and the result, for a device change.
   void reset();

   // Called once per drawn frame with the depth view the effects will use.
   // Returns true when the depth is validated.
   bool tick(ID3D11Device *device, ID3D11DeviceContext *context,
      ID3D11VertexShader *vertex, ID3D11ShaderResourceView *depth);

private:
   static constexpr UINT kWidth = 64;
   static constexpr UINT kHeight = 36;

   bool initialize(ID3D11Device *device);
   void release();

   template<class Type> using Pointer = Microsoft::WRL::ComPtr<Type>;
   Pointer<ID3D11PixelShader> shader_;
   Pointer<ID3D11Texture2D> target_;
   Pointer<ID3D11RenderTargetView> targetView_;
   Pointer<ID3D11Texture2D> staging_;
   bool pending_ = false;
   bool verified_ = false;
   bool measuring_ = false;
   bool boundsValid_ = false;
   unsigned boundLeft_ = 0, boundTop_ = 0, boundRight_ = 0, boundBottom_ = 0;
   HRESULT last_ = S_OK;
   std::chrono::steady_clock::time_point next_{};
};

}
