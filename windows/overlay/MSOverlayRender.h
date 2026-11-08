#pragma once

#include "../platform/MSWin32.h"
#include "../transport/MSColorPacket.h"
#include "../transport/MSDepthPacket.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <vector>

namespace prismshade::windows {

class OverlayRender {
public:
   bool initialize(HWND window, std::uint64_t adapter);
   bool resize(UINT width, UINT height);
   bool import_color(const ColorFrame &frame);
   // A captured window frame (ADR 0038): the region of `frame` at `left`,
   // `top` becomes the scene color. There is no depth on this path.
   bool import_capture(ID3D11Texture2D *frame, UINT left, UINT top, UINT width, UINT height);
   bool upload_depth(const DepthHeader &header, const std::vector<float> &pixels);
   bool preview();
   // `waitForRefresh` presents on the next refresh; without it the frame goes
   // to the window at once and DWM shows the newest at its next composition,
   // which is how the window capture path, paced by the frames it receives,
   // keeps a frame from waiting a refresh before it is presented.
   bool draw(bool depthReady, bool waitForRefresh);
   bool check_color();
   bool check_depth();
   // The scene color at one pixel, for the capture control: BGRA bytes.
   bool read_color(UINT x, UINT y, unsigned char *bgra);
   ID3D11Device *device() const { return device_.Get(); }
   // Whether DXGI accepted a frame queue of one.
   bool frame_latency_limited() const { return frameLatencyLimited_; }
   HRESULT last_result() const { return lastResult_; }
   std::uint64_t copied_index() const { return copiedIndex_; }

private:
   bool succeeded(HRESULT result) { lastResult_ = result; return SUCCEEDED(result); }
   HRESULT lastResult_ = S_OK;
   bool frameLatencyLimited_ = false;
   template<class Type> using Pointer = Microsoft::WRL::ComPtr<Type>;
   Pointer<ID3D11Device> device_;
   Pointer<ID3D11DeviceContext> context_;
   Pointer<IDXGISwapChain1> swap_;
   Pointer<ID3D11VertexShader> vertex_;
   Pointer<ID3D11PixelShader> pixel_;
   Pointer<ID3D11SamplerState> sampler_;
   Pointer<ID3D11Buffer> screenBuffer_;
   Pointer<ID3D11DepthStencilState> depthState_;
   Pointer<ID3D11RenderTargetView> output_;
   Pointer<ID3D11Texture2D> outputDepth_;
   Pointer<ID3D11DepthStencilView> outputDepthView_;
   Pointer<ID3D11Texture2D> shared_;
   Pointer<IDXGIKeyedMutex> ownership_;
   Pointer<ID3D11Texture2D> color_;
   Pointer<ID3D11ShaderResourceView> colorView_;
   Pointer<ID3D11Texture2D> depth_;
   Pointer<ID3D11ShaderResourceView> depthView_;
   Pointer<ID3D11Texture2D> controlReadback_;
   Pointer<ID3D11Texture2D> controlDepthReadback_;
   std::uint64_t sharedHandle_ = 0;
   std::uint64_t copiedIndex_ = 0;
   std::uint64_t generation_ = 0;
   std::uint64_t session_ = 0;
   UINT width_ = 640;
   UINT height_ = 360;
};

}
